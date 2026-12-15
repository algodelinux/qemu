/*
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Video recorder and screenshot helper for QEMU UI
 */
#ifndef UI_VIDEO_RECORDER_H
#define UI_VIDEO_RECORDER_H

#include "ui/console.h"
#include "qapi/error.h"

typedef struct VideoRecorder VideoRecorder;

VideoRecorder *video_recorder_create(QemuConsole *con);
void video_recorder_free(VideoRecorder *vr);

bool video_recorder_is_active(VideoRecorder *vr);

int video_recorder_start(VideoRecorder *vr, const char *filename,
                         int fps, Error **errp);
void video_recorder_stop(VideoRecorder *vr);

int video_recorder_screenshot(QemuConsole *con, const char *filename,
                              Error **errp);

#endif
