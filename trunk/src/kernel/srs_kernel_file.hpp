//
// Copyright (c) 2013-2025 The SRS Authors
//
// SPDX-License-Identifier: MIT
//

#ifndef SRS_KERNEL_FILE_HPP
#define SRS_KERNEL_FILE_HPP

#include <srs_core.hpp>

#include <srs_kernel_io.hpp>

#include <string>
#include <deque>

// for srs-librtmp, @see https://github.com/ossrs/srs/issues/213
#ifndef _WIN32
#include <sys/uio.h>
#endif

class SrsFileReader;

/**
 * file writer, to write to file.
 */
class SrsFileWriter : public ISrsWriteSeeker
{
private:
    std::string path_;
    FILE *fp_;
    char *buf_;
private:
    // The bytes between two marks of the written data, zero when the drop is off, see set_drop_cache.
    int64_t drop_range_;
    // The age of the written data to drop it from the page cache.
    srs_utime_t drop_delay_;
    // The head of the file, [0, drop_keep_), stays in the page cache until close, see keep_cache_head.
    int64_t drop_keep_;
    // The write position of the file, and the position of the last mark.
    int64_t pos_;
    int64_t marked_;
    // The data before dropped_ was dropped from the page cache, except the head.
    int64_t dropped_;
    // The marks of the written data, the end of each range and the time it was written, oldest first.
    std::deque<std::pair<int64_t, srs_utime_t> > marks_;
public:
    SrsFileWriter();
    virtual ~SrsFileWriter();
public:
    /**
     * set io buf size
    */
   virtual srs_error_t set_iobuf_size(int size);
    // Drop the written data from the page cache once it is delay old, for a file written once and read by another
    // process: without it, the page cache of the file stays charged to this process until the kernel reclaims it.
    // The kernel writes the dirty pages back by itself within ~35 s, so after the delay the data is clean and the drop
    // only frees memory, with no I/O in this thread. Every range bytes, the writer marks the written data and its time,
    // then drops the marks older than delay. The head stays until close, see keep_cache_head. The data written in the
    // last delay before close stays in the page cache, see SrsDvrCacheDropper. Call it after open; close turns it off.
    // @remark Linux only. Elsewhere the data stays in the page cache.
    virtual void set_drop_cache(int64_t range, srs_utime_t delay);
    // Keep [0, size) in the page cache until close, because the muxer writes it again at close, and a write to a
    // dropped page reads it back from the disk first.
    virtual void keep_cache_head(int64_t size);

    /**
     * open file writer, in truncate mode.
     * @param p a string indicates the path of file to open.
     */
    virtual srs_error_t open(std::string p);
    /**
     * open file writer, in append mode.
     * @param p a string indicates the path of file to open.
     */
    virtual srs_error_t open_append(std::string p);
    /**
     * close current writer.
     * @remark user can reopen again.
     */
    virtual void close();
public:
    virtual bool is_open();
    virtual void seek2(int64_t offset);
    virtual int64_t tellg();
// Interface ISrsWriteSeeker
public:
    virtual srs_error_t write(void* buf, size_t count, ssize_t* pnwrite);
    virtual srs_error_t writev(const iovec* iov, int iovcnt, ssize_t* pnwrite);
    virtual srs_error_t lseek(off_t offset, int whence, off_t* seeked);
private:
    virtual void drop_cache_step();
};

// The file reader factory.
class ISrsFileReaderFactory
{
public:
    ISrsFileReaderFactory();
    virtual ~ISrsFileReaderFactory();
public:
    virtual SrsFileReader* create_file_reader();
};

/**
 * file reader, to read from file.
 */
class SrsFileReader : public ISrsReadSeeker
{
private:
    std::string path;
    int fd;
public:
    SrsFileReader();
    virtual ~SrsFileReader();
public:
    /**
     * open file reader.
     * @param p a string indicates the path of file to open.
     */
    virtual srs_error_t open(std::string p);
    /**
     * close current reader.
     * @remark user can reopen again.
     */
    virtual void close();
public:
    // TODO: FIXME: extract interface.
    virtual bool is_open();
    virtual int64_t tellg();
    virtual void skip(int64_t size);
    virtual int64_t seek2(int64_t offset);
    virtual int64_t filesize();
// Interface ISrsReadSeeker
public:
    virtual srs_error_t read(void* buf, size_t count, ssize_t* pnread);
    virtual srs_error_t lseek(off_t offset, int whence, off_t* seeked);
};

// For utest to mock it.
typedef int (*srs_open_t)(const char* path, int oflag, ...);
typedef ssize_t (*srs_write_t)(int fildes, const void* buf, size_t nbyte);
typedef ssize_t (*srs_read_t)(int fildes, void* buf, size_t nbyte);
typedef off_t (*srs_lseek_t)(int fildes, off_t offset, int whence);
typedef int (*srs_close_t)(int fildes);


typedef FILE* (*srs_fopen_t)(const char* path, const char* mode);
typedef size_t (*srs_fwrite_t)(const void* ptr, size_t size, size_t nitems, 
                             FILE* stream);
typedef size_t (*srs_fread_t)(void* ptr, size_t size, size_t nitems, 
                            FILE* stream);                             
typedef int (*srs_fseek_t)(FILE* stream, long offset, int whence);
typedef int (*srs_fclose_t)(FILE* stream);
typedef long (*srs_ftell_t)(FILE* stream);
typedef int (*srs_setvbuf_t)(FILE* stream, char* buf, int type, size_t size);
// Drop the clean pages of a range of the file from the page cache, a size of zero meaning up to the end.
typedef int (*srs_drop_cache_t)(int fd, int64_t offset, int64_t size);
// The clock of the page cache drop.
typedef srs_utime_t (*srs_drop_cache_clock_t)();

#endif

