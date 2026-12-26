#pragma once

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/stat.h>

#ifdef _WIN32
#include <io.h>

static int page_seek(FILE *file, uint64_t offset) {
    return _fseeki64(file, (__int64)offset, SEEK_SET);
}

static int page_is_regular(FILE *file) {
    int fd = _fileno(file);
    struct __stat64 info;
    return fd >= 0 && GetFileType((HANDLE)_get_osfhandle(fd)) == FILE_TYPE_DISK &&
           _fstat64(fd, &info) == 0 && (info.st_mode & _S_IFMT) == _S_IFREG;
}
#else
static int page_seek(FILE *file, uint64_t offset) {
    return fseeko(file, (off_t)offset, SEEK_SET);
}

static int page_is_regular(FILE *file) {
    struct stat info;
    return fstat(fileno(file), &info) == 0 && S_ISREG(info.st_mode);
}
#endif

/* Own the opened stream on every exit. Rewind only this already opened
 * descriptor, so a pathname replacement can never become a retry target. */
static char *read_file_page(FILE *file, uint64_t offset, size_t max_bytes,
                            size_t *read_bytes, int *has_more,
                            fs_read_retry_check check, void *context) {
    if (!file)
        return NULL;
    if (max_bytes > SIZE_MAX - 2 || offset > INT64_MAX || page_seek(file, offset) != 0) {
        fclose(file);
        return NULL;
    }
    char *buffer = malloc(max_bytes + 2);
    if (!buffer) {
        fclose(file);
        return NULL;
    }
    if (check) {
        errno = 0;
#ifdef _WIN32
        _set_doserrno(0);
#endif
    }
    size_t got = fread(buffer, 1, max_bytes + 1, file);
    int read_errno = errno;
    int error = ferror(file);
    if (error && check) {
        int transient = read_errno == EINTR || read_errno == EAGAIN;
#ifdef _WIN32
        unsigned long device_error = 0;
        _get_doserrno(&device_error);
        transient |= device_error == ERROR_LOCK_VIOLATION;
#endif
        if (transient && page_is_regular(file) && check(context)) {
            clearerr(file);
            if (page_seek(file, offset) == 0) {
                got = fread(buffer, 1, max_bytes + 1, file);
                error = ferror(file);
            }
        }
    }
    fclose(file);
    if (error) {
        free(buffer);
        return NULL;
    }
    size_t length = got > max_bytes ? max_bytes : got;
    if (read_bytes)
        *read_bytes = length;
    if (has_more)
        *has_more = got > max_bytes;
    buffer[length] = '\0';
    return buffer;
}
