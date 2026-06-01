#include <stdio.h>

#ifndef _log_H
#define _log_H

#define LOG_NORMAL_SEQ "\x1b[0m"
#define LOG_DEBUG_SEQ "\x1b[1;30m"
#define LOG_ERROR_SEQ "\x1b[1;31m"
#define LOG_WARN_SEQ "\x1b[1;33m"

#ifdef __cplusplus
extern "C" {
#endif

FILE* log_get_fd();
void log_set_fd(FILE* fd);
void log_close_fd(void);

#ifdef __cplusplus
}
#endif

//changed how logging works. added flushes to ensure logs are written immediately, and also added support for logging to a file (while still logging to stdout). the log_set_fd and log_get_fd functions are used to manage the file pointer for the log file.
#define _log(seq, ...) do { \
    printf(seq __VA_ARGS__); \
    fflush(stdout); \
    FILE* _log_fd = log_get_fd(); \
    if (_log_fd != NULL) { \
        fprintf(_log_fd, __VA_ARGS__); \
        fflush(_log_fd); \
    } \
} while (0)

#define log_info(...) {\
    _log(LOG_NORMAL_SEQ, __VA_ARGS__);\
}

#define log_debug(...) {\
    _log(LOG_DEBUG_SEQ, __VA_ARGS__);\
}

#define log_error(...) {\
    _log(LOG_ERROR_SEQ, __VA_ARGS__);\
}

#define log_warn(...) {\
    _log(LOG_WARN_SEQ, __VA_ARGS__);\
}

#endif