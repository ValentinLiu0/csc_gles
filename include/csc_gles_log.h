#ifndef CSC_GLES_LOG_H
#define CSC_GLES_LOG_H

#ifdef __ANDROID__
#define CSC_GLES_LOG_TAG "csc_gles"
#ifndef LOG_TAG
#define LOG_TAG CSC_GLES_LOG_TAG
#endif
#include <log/log.h>
#define LOG_V(...) ALOGV(__VA_ARGS__)
#define LOG_D(...) ALOGD(__VA_ARGS__)
#define LOG_I(...) ALOGI(__VA_ARGS__)
#define LOG_W(...) ALOGW(__VA_ARGS__)
#define LOG_E(...) ALOGE(__VA_ARGS__)
#define LOG_F(...) ALOGE(__VA_ARGS__)
#else
#include <stdio.h>
#define LOG_V(fmt, ...) fprintf(stdout, "[V] %s@%s[:%d]: " fmt, __func__, __FILE_NAME__, __LINE__, ##__VA_ARGS__)
#define LOG_D(fmt, ...) fprintf(stdout, "[D] %s@%s[:%d]: " fmt, __func__, __FILE_NAME__, __LINE__, ##__VA_ARGS__)
#define LOG_I(fmt, ...) fprintf(stdout, "[I] %s@%s[:%d]: " fmt, __func__, __FILE_NAME__, __LINE__, ##__VA_ARGS__)
#define LOG_W(fmt, ...) fprintf(stdout, "[W] %s@%s[:%d]: " fmt, __func__, __FILE_NAME__, __LINE__, ##__VA_ARGS__)
#define LOG_E(fmt, ...) fprintf(stderr, "[E] %s@%s[:%d]: " fmt, __func__, __FILE_NAME__, __LINE__, ##__VA_ARGS__)
#define LOG_F(fmt, ...) fprintf(stderr, "[F] %s@%s[:%d]: " fmt, __func__, __FILE_NAME__, __LINE__, ##__VA_ARGS__)
#endif

#endif // CSC_GLES_LOG_H
