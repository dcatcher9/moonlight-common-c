#pragma once

#include "Limelight.h"

#define VIDEO_RECEIVE_TIMEOUT_MS 10000

// Owned by the video receive thread. A valid packet can extend the silence
// deadline, but must not postpone the startup deadline for a complete keyframe.
typedef struct _VIDEO_RECEIVE_TIMING {
    uint64_t startMs;
    uint64_t firstPacketMs;
    uint64_t lastPacketMs;
    bool receivedPacket;
    bool receivedKeyFrame;
} VIDEO_RECEIVE_TIMING;

static inline void videoPacketAccepted(VIDEO_RECEIVE_TIMING* timing, uint64_t nowMs) {
    if (!timing->receivedPacket) {
        timing->firstPacketMs = nowMs;
        timing->receivedPacket = true;
    }
    timing->lastPacketMs = nowMs;
}

static inline int videoReceiveTimeout(const VIDEO_RECEIVE_TIMING* timing, uint64_t nowMs) {
    uint64_t last = timing->receivedPacket ? timing->lastPacketMs : timing->startMs;
    if (nowMs - last >= VIDEO_RECEIVE_TIMEOUT_MS) {
        return ML_ERROR_NO_VIDEO_TRAFFIC;
    }
#ifndef LC_FUZZING
    if (timing->receivedPacket && !timing->receivedKeyFrame &&
            nowMs - timing->firstPacketMs >= VIDEO_RECEIVE_TIMEOUT_MS) {
        return ML_ERROR_NO_VIDEO_FRAME;
    }
#endif
    return 0;
}
