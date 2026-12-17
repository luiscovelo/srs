//
// Copyright (c) 2013-2025 The SRS Authors
//
// SPDX-License-Identifier: MIT
//

#include <srs_kernel_file.hpp>

// for srs-librtmp, @see https://github.com/ossrs/srs/issues/213
#ifndef _WIN32
#include <unistd.h>
#include <sys/uio.h>
#endif

#include <fcntl.h>
#include <sys/stat.h>
#include <sstream>
using namespace std;

#include <srs_kernel_log.hpp>
#include <srs_kernel_error.hpp>
#include <srs_kernel_utility.hpp>

// For utest to mock it.
srs_open_t _srs_open_fn = ::open;
srs_write_t _srs_write_fn = ::write;
srs_read_t _srs_read_fn = ::read;
srs_lseek_t _srs_lseek_fn = ::lseek;
srs_close_t _srs_close_fn = ::close;

srs_fopen_t _srs_fopen_fn = ::fopen;
srs_fwrite_t _srs_fwrite_fn = ::fwrite;
srs_fread_t _srs_fread_fn = ::fread;
srs_fseek_t _srs_fseek_fn = ::fseek;
srs_fclose_t _srs_fclose_fn = ::fclose;
srs_ftell_t _srs_ftell_fn = ::ftell;
srs_setvbuf_t _srs_setvbuf_fn = ::setvbuf;

static int srs_drop_cache(int fd, int64_t offset, int64_t size)
{
#ifdef __linux__
    return ::posix_fadvise(fd, offset, size, POSIX_FADV_DONTNEED);
#else
    return 0;
#endif
}

srs_drop_cache_t _srs_drop_cache_fn = srs_drop_cache;
srs_drop_cache_clock_t _srs_drop_cache_clock_fn = srs_get_system_time;

// The unit the kernel drops from the page cache.
static int64_t srs_page_size()
{
    static int64_t size = 0;
    if (!size) {
        long v = ::sysconf(_SC_PAGESIZE);
        size = v > 0 ? v : 4096;
    }
    return size;
}

SrsFileWriter::SrsFileWriter()
{
    fp_  = NULL;
    buf_ = NULL;
    drop_range_ = drop_keep_ = 0;
    drop_delay_ = 0;
    pos_ = marked_ = dropped_ = 0;
}

SrsFileWriter::~SrsFileWriter()
{
    close();
    srs_freepa(buf_);
}

srs_error_t SrsFileWriter::set_iobuf_size(int size)
{
    srs_error_t err = srs_success;

    if (fp_ == NULL) {
        return srs_error_new(ERROR_SYSTEM_FILE_NOT_OPEN, "file %s is not opened", path_.c_str());
    }

    srs_freepa(buf_);
    buf_ = size > 0 ? new char[size] : NULL;
    int r0 = _srs_setvbuf_fn(fp_, buf_, _IOFBF, size);
    if (r0) {
        return srs_error_new(ERROR_SYSTEM_FILE_SETVBUF, "setvbuf err, file=%s, r0=%d", path_.c_str(), r0);
    }

    return err;
}

void SrsFileWriter::set_drop_cache(int64_t range, srs_utime_t delay)
{
#ifdef __linux__
    marks_.clear();
    if (fp_ == NULL || range <= 0) {
        drop_range_ = 0;
        return;
    }

    int64_t page = srs_page_size();
    drop_range_ = srs_max(page, range / page * page);
    drop_delay_ = srs_max(0, delay);
    drop_keep_ = srs_max(drop_keep_, page);

    // The ranges start at the page of the write position, which is zero for a file opened to write.
    marked_ = pos_;
    dropped_ = pos_ / page * page;
#endif
}

void SrsFileWriter::keep_cache_head(int64_t size)
{
    int64_t page = srs_page_size();
    drop_keep_ = srs_max(drop_keep_, (size + page - 1) / page * page);
}

void SrsFileWriter::drop_cache_step()
{
    srs_utime_t now = _srs_drop_cache_clock_fn();

    // Mark the written data by whole pages: the last partial page is still being written.
    if (pos_ - marked_ >= drop_range_) {
        int64_t page = srs_page_size();
        marks_.push_back(std::make_pair(pos_ / page * page, now));
        marked_ = pos_;
    }

    // Drop the marks older than the delay. The kernel wrote their pages back by then, so the drop frees them without
    // any I/O. A page still dirty is written back by this call, in this thread, and not dropped.
    while (!marks_.empty() && now - marks_.front().second >= drop_delay_) {
        int64_t end = marks_.front().first;
        marks_.pop_front();

        int64_t start = srs_max(dropped_, drop_keep_);
        if (end <= start) {
            continue;
        }

        srs_utime_t starttime = srs_update_system_time();
        _srs_drop_cache_fn(fileno(fp_), start, end - start);
        srs_utime_t elapsed = srs_update_system_time() - starttime;
        if (elapsed > 10 * SRS_UTIME_MILLISECONDS) {
            srs_warn("drop cache of %s [%" PRId64 ", %" PRId64 ") took %dms, the pages may be dirty, consider a larger "
                "delay", path_.c_str(), start, end, srsu2msi(elapsed));
        }

        dropped_ = end;
    }
}

srs_error_t SrsFileWriter::open(string p)
{
    srs_error_t err = srs_success;
    
    if (fp_ != NULL) {
        return srs_error_new(ERROR_SYSTEM_FILE_ALREADY_OPENED, "file %s already opened", p.c_str());
    }
    
    if ((fp_ = _srs_fopen_fn(p.c_str(), "wb")) == NULL) {
        return srs_error_new(ERROR_SYSTEM_FILE_OPENE, "open file %s failed", p.c_str());
    }
    
    path_ = p;
    pos_ = 0;
    
    return err;
}

srs_error_t SrsFileWriter::open_append(string p)
{
    srs_error_t err = srs_success;
    
    if (fp_ != NULL) {
        return srs_error_new(ERROR_SYSTEM_FILE_ALREADY_OPENED, "file %s already opened", p.c_str());
    }
    
    if ((fp_ = _srs_fopen_fn(p.c_str(), "ab")) == NULL) {
        return srs_error_new(ERROR_SYSTEM_FILE_OPENE, "open file %s failed", p.c_str());
    }
    
    path_ = p;
    pos_ = 0;

    // Writes go to the end of the file.
    struct stat st;
    if (::fstat(fileno(fp_), &st) == 0) {
        pos_ = st.st_size;
    }
    
    return err;
}

void SrsFileWriter::close()
{
    if (fp_ ==  NULL) {
        return;
    }

    if (_srs_fclose_fn(fp_) < 0) {
        srs_warn("close file %s failed", path_.c_str());
    }
    fp_ = NULL;

    drop_range_ = drop_keep_ = 0;
    drop_delay_ = 0;
    pos_ = marked_ = dropped_ = 0;
    marks_.clear();
    
    return;
}

bool SrsFileWriter::is_open()
{
    return fp_ != NULL;
}

void SrsFileWriter::seek2(int64_t offset)
{
    srs_assert(is_open());

    int r0 = _srs_fseek_fn(fp_, (long)offset, SEEK_SET);
    srs_assert(r0 != -1);
    pos_ = offset;
}

int64_t SrsFileWriter::tellg()
{
    srs_assert(is_open());

    return _srs_ftell_fn(fp_);
}

srs_error_t SrsFileWriter::write(void* buf, size_t count, ssize_t* pnwrite)
{
    srs_error_t err = srs_success;

    if (fp_ == NULL) {
        return srs_error_new(ERROR_SYSTEM_FILE_NOT_OPEN, "file %s is not opened", path_.c_str());
    }
    
    size_t n = _srs_fwrite_fn(buf, 1, count, fp_);
    if (n != count) {
        return srs_error_new(ERROR_SYSTEM_FILE_WRITE, "write to file %s failed", path_.c_str());
    }

    pos_ += n;
    if (drop_range_ > 0) {
        drop_cache_step();
    }

    if (pnwrite != NULL) {
        *pnwrite = (ssize_t)n;
    }

    return err;
}

srs_error_t SrsFileWriter::writev(const iovec* iov, int iovcnt, ssize_t* pnwrite)
{
    srs_error_t err = srs_success;
    
    ssize_t nwrite = 0;
    for (int i = 0; i < iovcnt; i++) {
        const iovec* piov = iov + i;
        ssize_t this_nwrite = 0;
        if ((err = write(piov->iov_base, piov->iov_len, &this_nwrite)) != srs_success) {
            return srs_error_wrap(err, "writev");
        }
        nwrite += this_nwrite;
    }

    if (pnwrite) {
        *pnwrite = nwrite;
    }

    return err;
}

srs_error_t SrsFileWriter::lseek(off_t offset, int whence, off_t* seeked)
{
    srs_assert(is_open());

    if (_srs_fseek_fn(fp_, (long)offset, whence) == -1) {
        return srs_error_new(ERROR_SYSTEM_FILE_SEEK, "seek file");
    }

    if (seeked || whence != SEEK_SET) {
        int64_t pos = _srs_ftell_fn(fp_);
        if (seeked) {
            *seeked = pos;
        }
        pos_ = pos;
    } else {
        pos_ = offset;
    }

    return srs_success;
}

ISrsFileReaderFactory::ISrsFileReaderFactory()
{
}

ISrsFileReaderFactory::~ISrsFileReaderFactory()
{
}

SrsFileReader* ISrsFileReaderFactory::create_file_reader()
{
    return new SrsFileReader();
}

SrsFileReader::SrsFileReader()
{
    fd = -1;
}

SrsFileReader::~SrsFileReader()
{
    close();
}

srs_error_t SrsFileReader::open(string p)
{
    srs_error_t err = srs_success;
    
    if (fd > 0) {
        return srs_error_new(ERROR_SYSTEM_FILE_ALREADY_OPENED, "file %s already opened", path.c_str());
    }
    
    if ((fd = _srs_open_fn(p.c_str(), O_RDONLY)) < 0) {
        return srs_error_new(ERROR_SYSTEM_FILE_OPENE, "open file %s failed", p.c_str());
    }
    
    path = p;
    
    return err;
}

void SrsFileReader::close()
{
    int ret = ERROR_SUCCESS;
    
    if (fd < 0) {
        return;
    }
    
    if (_srs_close_fn(fd) < 0) {
        srs_warn("close file %s failed. ret=%d", path.c_str(), ret);
    }
    fd = -1;
    
    return;
}

bool SrsFileReader::is_open()
{
    return fd > 0;
}

int64_t SrsFileReader::tellg()
{
    return (int64_t)_srs_lseek_fn(fd, 0, SEEK_CUR);
}

void SrsFileReader::skip(int64_t size)
{
    off_t r0 = _srs_lseek_fn(fd, (off_t)size, SEEK_CUR);
    srs_assert(r0 != -1);
}

int64_t SrsFileReader::seek2(int64_t offset)
{
    return (int64_t)_srs_lseek_fn(fd, (off_t)offset, SEEK_SET);
}

int64_t SrsFileReader::filesize()
{
    int64_t cur = tellg();
    int64_t size = (int64_t)_srs_lseek_fn(fd, 0, SEEK_END);
    
    off_t r0 = _srs_lseek_fn(fd, (off_t)cur, SEEK_SET);
    srs_assert(r0 != -1);
    
    return size;
}

srs_error_t SrsFileReader::read(void* buf, size_t count, ssize_t* pnread)
{
    srs_error_t err = srs_success;
    
    ssize_t nread;
    // TODO: FIXME: use st_read.
#ifdef _WIN32
    if ((nread = _read(fd, buf, (unsigned int)count)) < 0) {
#else
    if ((nread = _srs_read_fn(fd, buf, count)) < 0) {
#endif
        return srs_error_new(ERROR_SYSTEM_FILE_READ, "read from file %s failed", path.c_str());
    }
    
    if (nread == 0) {
        return srs_error_new(ERROR_SYSTEM_FILE_EOF, "file EOF");
    }
    
    if (pnread != NULL) {
        *pnread = nread;
    }
    
    return err;
}

srs_error_t SrsFileReader::lseek(off_t offset, int whence, off_t* seeked)
{
    off_t sk = _srs_lseek_fn(fd, offset, whence);
    if (sk < 0) {
        return srs_error_new(ERROR_SYSTEM_FILE_SEEK, "seek %d failed", (int)sk);
    }
    
    if (seeked) {
        *seeked = sk;
    }
    
    return srs_success;
}

