/*
 * Copyright 2012 Michael Chen <omxcodec@gmail.com>
 * Copyright 2015 The CyanogenMod Project
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#define LOG_TAG "FFMPEG"
#include <log/log.h>

#include <limits.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>

#include <cutils/properties.h>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/avutil.h>
#include <libavutil/mem.h>
}

#include "ffmpeg_utils.h"

// log
static int flags;
static pthread_mutex_t s_log_mutex = PTHREAD_MUTEX_INITIALIZER;

namespace android {

//////////////////////////////////////////////////////////////////////////////////
// log
//////////////////////////////////////////////////////////////////////////////////
static void sanitize(uint8_t *line){
    while(*line){
        if(*line < 0x08 || (*line > 0x0D && *line < 0x20))
            *line='?';
        line++;
    }
}

static int av_log_level_to_android(int level) {
    if (level <= AV_LOG_ERROR) {
        return ANDROID_LOG_ERROR;
    } else if (level <= AV_LOG_WARNING) {
        return ANDROID_LOG_WARN;
    } else if (level <= AV_LOG_INFO) {
        return ANDROID_LOG_INFO;
    } else if (level <= AV_LOG_VERBOSE) {
        return ANDROID_LOG_DEBUG;
    } else {
        return ANDROID_LOG_VERBOSE;
    }
}

void nam_av_log_callback(void* ptr, int level, const char* fmt, va_list vl)
{
    static int print_prefix = 1;
    static int count;
    static int prev_prio = ANDROID_LOG_INFO;
    static char prev[1024];
    char line[1024];

    if (level > av_log_get_level())
        return;

    int prio = av_log_level_to_android(level);

    pthread_mutex_lock(&s_log_mutex);
    av_log_format_line(ptr, level, fmt, vl, line, sizeof(line), &print_prefix);

    if (print_prefix && (flags & AV_LOG_SKIP_REPEATED) && !strcmp(line, prev)){
        count++;
        pthread_mutex_unlock(&s_log_mutex);
        return;
    }
    if (count > 0) {
        LOG_PRI(prev_prio, LOG_TAG, "Last message repeated %d times\n", count);
        count = 0;
    }
    snprintf(prev, sizeof(prev), "%s", line);
    prev_prio = prio;
    sanitize((uint8_t *)line);

#if 0
    LOG_PRI(prio, LOG_TAG, "%s", line);
#else
#define LOG_BUF_SIZE 1024
    static char g_msg[LOG_BUF_SIZE];
    static size_t g_msg_len = 0;
    static int g_msg_prio = ANDROID_LOG_INFO;

    size_t line_len = strlen(line);
    bool saw_lf = (strchr(line, '\n') != NULL);

    if (g_msg_len > 0 && g_msg_len + line_len >= LOG_BUF_SIZE) {
        g_msg[g_msg_len] = '\0';
        LOG_PRI(g_msg_prio, LOG_TAG, "%s", g_msg);
        g_msg_len = 0;
    }

    if (g_msg_len == 0) {
        g_msg_prio = prio;
    }

    size_t copy_len = line_len;
    if (copy_len >= LOG_BUF_SIZE - 1) {
        copy_len = LOG_BUF_SIZE - 1;
    }
    memcpy(g_msg + g_msg_len, line, copy_len);
    g_msg_len += copy_len;
    g_msg[g_msg_len] = '\0';

    if (saw_lf || g_msg_len >= LOG_BUF_SIZE - 1) {
        LOG_PRI(g_msg_prio, LOG_TAG, "%s", g_msg);
        g_msg_len = 0;
        g_msg[0] = '\0';
    }
#endif
    pthread_mutex_unlock(&s_log_mutex);
}

void nam_av_log_set_flags(int arg)
{
    flags = arg;
}

//////////////////////////////////////////////////////////////////////////////////
// constructor and destructor
//////////////////////////////////////////////////////////////////////////////////

static int parseLogLevel(const char* s) {
    if (strcmp(s, "quiet") == 0)
        return AV_LOG_QUIET;
    else if (strcmp(s, "panic") == 0)
        return AV_LOG_PANIC;
    else if (strcmp(s, "fatal") == 0)
        return AV_LOG_FATAL;
    else if (strcmp(s, "error") == 0)
        return AV_LOG_ERROR;
    else if (strcmp(s, "warning") == 0)
        return AV_LOG_WARNING;
    else if (strcmp(s, "info") == 0)
        return AV_LOG_INFO;
    else if (strcmp(s, "verbose") == 0)
        return AV_LOG_VERBOSE;
    else if (strcmp(s, "debug") == 0)
        return AV_LOG_DEBUG;
    else if (strcmp(s, "trace") == 0)
        return AV_LOG_TRACE;
    else {
        ALOGE("unsupported loglevel: %s", s);
        return AV_LOG_INFO;
    }
}

/**
 * To set ffmpeg log level, type this command on the console before starting playback:
 *     setprop vendor.ffmpeg.loglevel [quiet|panic|fatal|error|warning|info|verbose|debug|trace]
*/
__attribute__((constructor))
static void initFFmpeg()
{
    char pval[PROPERTY_VALUE_MAX];

    if (property_get("vendor.ffmpeg.loglevel", pval, "") > 0 ||
        property_get("debug.ffmpeg.loglevel", pval, "info") > 0) {
        av_log_set_level(parseLogLevel(pval));
    } else {
        av_log_set_level(AV_LOG_INFO);
    }

    nam_av_log_set_flags(AV_LOG_SKIP_REPEATED);
    av_log_set_callback(nam_av_log_callback);

    ALOGI("FFMPEG initialized: %s", av_version_info());
}

//////////////////////////////////////////////////////////////////////////////////
// misc
//////////////////////////////////////////////////////////////////////////////////

bool setup_vorbis_extradata(uint8_t **extradata, int *extradata_size,
        const uint8_t *header_start[3], const int header_len[3])
{
    uint8_t *p = NULL;
    int64_t len = 0;
    int i = 0;

    for (i = 0; i < 3; i++) {
        if (header_len[i] < 0 || (header_len[i] > 0 && !header_start[i])) {
            ALOGE("invalid vorbis header[%d]: ptr=%p len=%d", i, header_start[i], header_len[i]);
            return false;
        }
        len += header_len[i];
    }
    if (header_len[0] <= 0 || header_len[2] <= 0 || len > INT_MAX / 2) {
        ALOGE("incomplete or oversized vorbis headers (%d, %d, %d)",
              header_len[0], header_len[1], header_len[2]);
        return false;
    }
    p = *extradata = (uint8_t *)av_mallocz(64 + len + len/255);
    if (!p) {
        ALOGE("oom for vorbis extradata");
        return false;
    }

    *p++ = 2;
    p += av_xiphlacing(p, header_len[0]);
    p += av_xiphlacing(p, header_len[1]);
    for (i = 0; i < 3; i++) {
        if (header_len[i] > 0) {
            memcpy(p, header_start[i], header_len[i]);
            p += header_len[i];
        }
    }
    *extradata_size = p - *extradata;

    return true;
}

}  // namespace android

