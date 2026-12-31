/*
 * SPDX-License-Identifier: Apache-2.0
 * Copyright (C) 2020 Raspberry Pi Ltd
 */

#include "localfileextractthread.h"
#include "config.h"
#include "systemmemorymanager.h"
#include <archive.h>
#include <archive_entry.h>

#include <QUrl>
#include <QDebug>

#include <cstring>

namespace {

// True when the header belongs to a single-stream compression format that holds
// exactly one decompressed disk image (.img.gz, .img.xz, .img.zst, ...).
//
// These must be decompressed with libarchive's "raw" format only: when the real
// archive formats are enabled as well, the tar bidder can claim a decompressed
// payload that begins with zero blocks, report EOF for the header and then fail
// every read.  That misdetection previously made the imager copy the compressed
// file verbatim onto the storage device while reporting success.
bool hasSingleStreamCompressionMagic(const char *data, qint64 len)
{
    if (data == nullptr || len <= 0)
        return false;

    const auto startsWith = [data, len](const char *magic, qint64 magicLen) {
        return len >= magicLen && std::memcmp(data, magic, static_cast<size_t>(magicLen)) == 0;
    };

    if (startsWith("\x1f\x8b", 2))                  return true;  // gzip
    if (startsWith("\xfd\x37\x7a\x58\x5a\x00", 6))  return true;  // xz / lzma
    if (startsWith("\x28\xb5\x2f\xfd", 4))          return true;  // zstd
    if (startsWith("BZh", 3))                       return true;  // bzip2
    if (startsWith("\x1f\x9d", 2))                  return true;  // compress (.Z)
    if (startsWith("\x04\x22\x4d\x18", 4))          return true;  // lz4 frame

    return false;
}

// True for real archive formats that have to be extracted entry-by-entry.
bool hasArchiveMagic(const char *data, qint64 len)
{
    if (data == nullptr || len <= 0)
        return false;

    const auto startsWith = [data, len](const char *magic, qint64 magicLen) {
        return len >= magicLen && std::memcmp(data, magic, static_cast<size_t>(magicLen)) == 0;
    };

    // zip (normal, empty and spanned signatures)
    if (startsWith("PK\x03\x04", 4) || startsWith("PK\x05\x06", 4) || startsWith("PK\x07\x08", 4))
        return true;
    // 7-zip
    if (startsWith("\x37\x7a\xbc\xaf\x27\x1c", 6))
        return true;

    return false;
}

} // namespace

LocalFileExtractThread::LocalFileExtractThread(const QByteArray &url, const QByteArray &dst, const QByteArray &expectedHash, QObject *parent)
    : DownloadExtractThread(url, dst, expectedHash, parent)
{
    // Prevent the machine from sleeping while the download/extraction is in progress.
    try
    {
        _suspendInhibitor = CreateSuspendInhibitor();
    }
    catch (...)
    {
        _suspendInhibitor = nullptr;
    }

    // Use the same optimal buffer sizing as compressed files for better performance
    size_t bufferSize = SystemMemoryManager::instance().getOptimalWriteBufferSize();
    _inputBuf = (char *) qMallocAligned(bufferSize, 4096);
    _inputBufSize = bufferSize;
}

LocalFileExtractThread::~LocalFileExtractThread()
{
    _cancelled = true;
    
    // Ensure input file is always closed to prevent file handle leaks
    if (_inputfile.isOpen()) {
        _inputfile.close();
    }
    
    wait();
    qFreeAligned(_inputBuf);

    // Release the inhibition on suspending the system.
    if (_suspendInhibitor != nullptr) {
        delete _suspendInhibitor;
    }
}

void LocalFileExtractThread::_cancelExtract()
{
    _cancelled = true;
    if (_inputfile.isOpen())
        _inputfile.close();
}

void LocalFileExtractThread::run()
{
    if (isImage() && !_openAndPrepareDevice())
        return;

    emit preparationStatusUpdate(tr("Opening image file..."));
    _timer.start();
    _inputfile.setFileName( QUrl(_url).toLocalFile() );
    if (!_inputfile.open(_inputfile.ReadOnly))
    {
        _onDownloadError(tr("Error opening image file"));
        _closeFiles();
        return;
    }
    _lastDlTotal = _inputfile.size();
    
    emit preparationStatusUpdate(tr("Starting extraction..."));

    // Test if this file can be handled by libarchive
    bool canUseArchive = false;
    if (isImage())
    {
        canUseArchive = _testArchiveFormat();
    }
    
    if (isImage() && canUseArchive)
        extractImageRun();  // Use libarchive for compressed/archive files
    else if (isImage() && !canUseArchive)
        extractRawImageRun();  // Direct copy for raw disk images
    else
        extractMultiFileRun();

    if (_cancelled)
        _closeFiles();
}

ssize_t LocalFileExtractThread::_on_read(struct archive *, const void **buff)
{
    if (_cancelled)
        return -1;

    *buff = _inputBuf;
    ssize_t len = _inputfile.read(_inputBuf, _inputBufSize);

    if (len > 0)
    {
        _lastDlNow += len;
        if (!_isImage)
        {
            _inputHash.addData(_inputBuf, len);
        }
        
        // Emit progress updates for local file extraction
        _emitProgressUpdate();
    }

    return len;
}

int LocalFileExtractThread::_on_close(struct archive *)
{
    _inputfile.close();
    return 0;
}

void LocalFileExtractThread::extractRawImageRun()
{
    qDebug() << "Extracting raw disk image (ISO/IMG/RAW) directly";
    
    qint64 totalBytes = _inputfile.size();
    qint64 bytesRead = 0;
    
    while (bytesRead < totalBytes && !_cancelled)
    {
        qint64 chunkSize = qMin((qint64)_inputBufSize, totalBytes - bytesRead);
        qint64 len = _inputfile.read(_inputBuf, chunkSize);
        
        if (len <= 0)
        {
            if (len < 0)
                _onDownloadError(tr("Error reading from image file"));
            break;
        }
        
        // Write the data directly to the output device
        size_t written = _writeFile(_inputBuf, len);
        if (written != (size_t)len)
        {
            _onDownloadError(tr("Error writing to device"));
            break;
        }
        
        bytesRead += len;
        _lastDlNow = bytesRead;
        
        // Emit progress updates
        _emitProgressUpdate();
    }
    
    if (!_cancelled && bytesRead == totalBytes)
    {
        qDebug() << "Raw image extraction completed successfully";
        _writeComplete();
    }
    else if (!_cancelled)
    {
        _onDownloadError(tr("Failed to read complete image file"));
    }
}

bool LocalFileExtractThread::_testArchiveFormat()
{
    // Save current file position
    qint64 originalPos = _inputfile.pos();

    // Sniff the header before asking libarchive to guess.  libarchive's probing is
    // not reliable for single-stream compressed images (the decompressed payload
    // may be claimed as an empty tar), and a false negative here used to make the
    // caller copy the *compressed* bytes verbatim onto the storage device while
    // still reporting success.
    char magic[16] = {0};
    qint64 readBytes = 0;
    {
        const qint64 sniffLen = qMin<qint64>(static_cast<qint64>(sizeof(magic)), _inputfile.size());
        if (sniffLen > 0)
        {
            _inputfile.seek(0);
            readBytes = _inputfile.read(magic, sniffLen);
            _inputfile.seek(originalPos);
        }
    }

    if (readBytes > 0 && hasSingleStreamCompressionMagic(magic, readBytes))
    {
        _rawStreamOnly = true;
        qDebug() << "Detected single-stream compressed image, decompressing with raw stream format";
        return true;
    }

    // Test if libarchive can handle this file format AND actually extract data from it
    struct archive *a = archive_read_new();
    struct archive_entry *entry;
    bool canUseArchive = false;
    
    // Configure libarchive to support all formats and filters
    archive_read_support_filter_all(a);
    archive_read_support_format_all(a);
    archive_read_support_format_raw(a);
    
    // Try to open the file with libarchive
    if (archive_read_open(a, this, NULL, &LocalFileExtractThread::_archive_read_test, &LocalFileExtractThread::_archive_close_test) == ARCHIVE_OK)
    {
        // Try to read the first header
        int r = archive_read_next_header(a, &entry);
        if (r == ARCHIVE_OK)
        {
            // Header can be read, but now test if we can actually read meaningful data
            // Try to read some data from the first entry
            char testBuf[1024];
            ssize_t dataSize = archive_read_data(a, testBuf, sizeof(testBuf));
            
            if (dataSize > 0)
            {
                // libarchive can both read the header AND extract data
                canUseArchive = true;
                qDebug() << "File can be handled by libarchive as archive format";
            }
            else
            {
                // libarchive can read the header but can't extract data (likely ISO/raw disk image)
                qDebug() << "File recognized by libarchive but no extractable data found, treating as raw disk image";
            }
        }
        else
        {
            // libarchive cannot read the header
            qDebug() << "File cannot be handled by libarchive, treating as raw disk image";
        }
    }
    else
    {
        qDebug() << "Failed to open file with libarchive, treating as raw disk image";
    }
    
    // Clean up
    archive_read_free(a);
    
    // Restore original file position
    _inputfile.seek(originalPos);

    // Last line of defence: never fall back to copying a file whose header says
    // it is an archive.  Extracting may still fail (and then reports an error),
    // but writing compressed bytes onto the card is never acceptable.
    if (!canUseArchive && readBytes > 0 && hasArchiveMagic(magic, readBytes))
    {
        qDebug() << "Archive magic detected even though libarchive probing failed,"
                    " using archive extraction";
        canUseArchive = true;
    }
    
    return canUseArchive;
}

// Static callback functions for archive format testing
ssize_t LocalFileExtractThread::_archive_read_test(struct archive *, void *client_data, const void **buff)
{
    LocalFileExtractThread *self = static_cast<LocalFileExtractThread *>(client_data);
    *buff = self->_inputBuf;
    return self->_inputfile.read(self->_inputBuf, self->_inputBufSize);
}

int LocalFileExtractThread::_archive_close_test(struct archive *, void *client_data)
{
    // Don't actually close the file during testing
    return ARCHIVE_OK;
}
