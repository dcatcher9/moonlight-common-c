#include "Limelight-internal.h"
#include "SdpPacketSize.h"
#include "VideoReceiveTiming.h"
#include "rs.h"

// Keep checks active in RelWithDebInfo, which is also used for local transport validation.
#undef assert
#define assert(condition) do { if (!(condition)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #condition); abort(); } } while (0)

int AppVersionQuad[4] = {7, 1, 500, -1};
STREAM_CONFIGURATION StreamConfig;
CONNECTION_LISTENER_CALLBACKS ListenerCallbacks;
DECODER_RENDERER_CALLBACKS VideoCallbacks;
AUDIO_RENDERER_CALLBACKS AudioCallbacks;
struct sockaddr_storage RemoteAddr;
uint16_t RtspPortNumber = 48010;
uint16_t VideoPortNumber = 47998;
uint32_t EncryptionFeaturesSupported;
uint32_t EncryptionFeaturesRequested;
uint32_t EncryptionFeaturesEnabled;
uint32_t SunshineFeatureFlags;
unsigned int StreamGammaVersion;
unsigned int HostSbsStrengthVersion;
bool AudioEncryptionEnabled;
bool HighQualitySurroundSupported;
bool HighQualitySurroundEnabled;
int AudioPacketDuration;
bool ReferenceFrameInvalidationSupported;
int NegotiatedVideoFormat;
volatile bool ConnectionInterrupted;
static int delivered;
static int expectedFrameNumber = 1;
static uint16_t expectedHostProcessingLatency;
static uint16_t expectedSourceId;
static int idrRequests;
static int expectedPayloadSize;
static unsigned char* expectedFrame;
static int expectedFrameSize;

// Platform.c supplies the real mutex/event primitives used by depacketizer teardown. These
// network lifecycle hooks must never run in this entirely in-process transport fixture.
int initializePlatformSockets(void) { assert(false); return -1; }
void cleanupPlatformSockets(void) { assert(false); }
void enterLowLatencyMode(void) { assert(false); }
void exitLowLatencyMode(void) { assert(false); }
int enet_initialize(void) { assert(false); return -1; }
void enet_deinitialize(void) { assert(false); }

static uint64_t nowMs = 100;
uint64_t LiGetMillis(void) { return nowMs; }
bool LiGetCurrentHostDisplayHdrMode(void) { return false; }
bool isReferenceFrameInvalidationEnabled(void) { return false; }
bool isReferenceFrameInvalidationSupportedByDecoder(void) { return false; }
void LiRequestIdrFrame(void) { ++idrRequests; }
void notifyKeyFrameReceived(void) {}
void connectionReceivedCompleteFrame(uint32_t frameIndex) { assert(frameIndex == (uint32_t)expectedFrameNumber); }
void connectionDetectedFrameLoss(uint32_t first, uint32_t last) { (void)first; (void)last; assert(false); }
void connectionSawFrame(uint32_t frameIndex) { assert(frameIndex == (uint32_t)expectedFrameNumber); }
void connectionSendFrameFecStatus(PSS_FRAME_FEC_STATUS status) { (void)status; }
void addrToUrlSafeString(struct sockaddr_storage* addr, char* str, size_t size) {
    (void)addr;
    snprintf(str, size, "127.0.0.1");
}

// Exercise the production SDP writer: the announced size must be the same size later
// used by the receiver/FEC, and account for GCM before applying the optional host cap.
static void announcePacketSize(const char* describe, int networkBudget, bool encrypted,
                              bool hostForcesEncryption, int expected) {
    int maximum;
    assert(parseVideoPacketSizeMaximum(describe, &maximum));
    memset(&StreamConfig, 0, sizeof(StreamConfig));
    StreamConfig.packetSize = networkBudget;
    StreamConfig.width = 1920;
    StreamConfig.height = 1080;
    StreamConfig.fps = 60;
    StreamConfig.bitrate = 20000;
    StreamConfig.audioConfiguration = AUDIO_CONFIGURATION_STEREO;
    StreamConfig.streamingRemotely = STREAM_CFG_LOCAL;
    StreamConfig.encryptionFlags = encrypted && !hostForcesEncryption ? ENCFLG_VIDEO : 0;
    NegotiatedVideoFormat = VIDEO_FORMAT_H265;
    RemoteAddr.ss_family = AF_INET;
    EncryptionFeaturesSupported = encrypted ? SS_ENC_VIDEO : 0;
    EncryptionFeaturesRequested = hostForcesEncryption ? SS_ENC_VIDEO : 0;
    EncryptionFeaturesEnabled = 0;
    AudioEncryptionEnabled = false;
    int length;
    char* announce = getSdpPayloadForStreamConfig(13, &length, maximum);
    assert(announce && length > 0);
    char attribute[100];
    snprintf(attribute, sizeof(attribute), "a=x-nv-video[0].packetSize:%d \r\n", expected);
    assert(strstr(announce, attribute));
    assert(StreamConfig.packetSize == expected);
    const char* featureFlags = strstr(announce, "a=x-ml-general.featureFlags:");
    if (IS_SUNSHINE()) {
        assert(featureFlags);
        assert(strtoul(featureFlags + strlen("a=x-ml-general.featureFlags:"), NULL, 10) & ML_FF_SOURCE_FRAME_ID_V1);
    }
    else {
        assert(!featureFlags);
    }
    assert(((EncryptionFeaturesEnabled & SS_ENC_VIDEO) != 0) == encrypted);
    free(announce);
}

static int submitDecodeUnit(PDECODE_UNIT unit) {
    assert(unit->frameNumber == expectedFrameNumber);
    assert(unit->frameHostProcessingLatency == expectedHostProcessingLatency);
    assert(unit->frameSourceId == expectedSourceId);
    assert(unit->fullLength == expectedFrameSize);
    int offset = 0;
    for (PLENTRY entry = unit->bufferList; entry; entry = entry->next) {
        assert(offset + entry->length <= expectedFrameSize);
        assert(memcmp(entry->data, expectedFrame + offset, entry->length) == 0);
        offset += entry->length;
    }
    assert(offset == expectedFrameSize);
    ++delivered;
    return DR_OK;
}

static void unexpectedPcm(const LI_DS5_HAPTICS_PCM_FRAME* frame) { (void)frame; assert(false); }
static void unexpectedIr(const LI_DS5_HAPTICS_IR_FRAME_V2* frame) { (void)frame; assert(false); }

static uint32_t announcedClientFeatures(uint32_t hostFeatures, bool pcm, bool ir) {
    SunshineFeatureFlags = hostFeatures;
    ListenerCallbacks.ds5HapticsPcm = pcm ? unexpectedPcm : NULL;
    ListenerCallbacks.ds5HapticsIrV2 = ir ? unexpectedIr : NULL;
    StreamConfig.packetSize = 1392;
    StreamConfig.encryptionFlags = 0;
    EncryptionFeaturesRequested = EncryptionFeaturesSupported = EncryptionFeaturesEnabled = 0;
    AudioEncryptionEnabled = false;
    int length;
    char* announce = getSdpPayloadForStreamConfig(13, &length, 0);
    assert(announce && length > 0);
    const char* attribute = "a=x-ml-general.featureFlags:";
    const char* flags = strstr(announce, attribute);
    assert(flags);
    uint32_t value = (uint32_t)strtoul(flags + strlen(attribute), NULL, 10);
    assert(strstr(flags + strlen(attribute), attribute) == NULL);
    free(announce);
    return value;
}

static void authoredHapticsSdpNegotiation(void) {
    // Initialize the same production SDP inputs as a normal unencrypted stream.
    SunshineFeatureFlags = 0;
    announcePacketSize("", 1392, false, false, 1392);
    const uint32_t shared = LI_FF_HOST_SBS_TELEMETRY_V2 |
                            LI_FF_ATOMIC_PRESENTATION_MODE_V2 | LI_FF_SOURCE_FRAME_ID_V1;
    const uint32_t marker = LI_FF_DS5_HAPTICS_CAPABILITIES_V2;
    const struct { uint32_t host; uint32_t none, pcm, ir; } cases[] = {
        {0, 0x1f, 0x1f, 0x1f},
        {shared, 0x1f, 0x1f, 0x1f}, // Current Sunshine 3D has no authored-haptics backend.
        {LI_FF_GAME_PROVIDER_V1, 0x1f, 0x1f, 0x1f}, // Game requires atomic v2 in both directions.
        {shared | LI_FF_GAME_PROVIDER_V1, 0x9f, 0x9f, 0x9f},
        {LI_FF_DS5_HAPTICS_PCM, 0x03, 0x07, 0x0b}, // Legacy client bits belong only to this profile.
        {shared | LI_FF_DS5_HAPTICS_PCM, 0x1f, 0x1f, 0x1f},
        {marker, 0x1f, 0x1f, 0x1f},
        {marker | LI_FF_DS5_HAPTICS_PCM, 0x1f, 0x3f, 0x1f}, // PCM never implies optional IR.
        {marker | LI_FF_DS5_HAPTICS_IR_V2, 0x1f, 0x1f, 0x5f},
        {shared | marker | LI_FF_DS5_HAPTICS_PCM | LI_FF_DS5_HAPTICS_IR_V2, 0x1f, 0x3f, 0x5f},
        {shared | LI_FF_GAME_PROVIDER_V1 | marker | LI_FF_DS5_HAPTICS_PCM | LI_FF_DS5_HAPTICS_IR_V2, 0x9f, 0xbf, 0xdf},
        {LI_FF_DS5_HAPTICS_IR_V2, 0x1f, 0x1f, 0x1f}, // The shared capability marker is required.
        {LI_FF_DS5_HAPTICS_PCM, 0x03, 0x07, 0x0b}, // Reconnecting cannot retain a modern profile.
        {shared, 0x1f, 0x1f, 0x1f}
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        assert(announcedClientFeatures(cases[i].host, false, false) == cases[i].none);
        assert(announcedClientFeatures(cases[i].host, true, false) == cases[i].pcm);
        assert(announcedClientFeatures(cases[i].host, false, true) == cases[i].ir);
    }
    ListenerCallbacks.ds5HapticsPcm = NULL;
    ListenerCallbacks.ds5HapticsIrV2 = NULL;
    SunshineFeatureFlags = 0;
}

static void recoverPacket(int maximum, int lostIndex, int codec, bool sourceIdSupported) {
    char sdp[100];
    snprintf(sdp, sizeof(sdp), "a=x-ss-video[0].maxPacketSize:%d\r\n", maximum);
    announcePacketSize(sdp, 1424, true, false, maximum);
    const int shardSize = StreamConfig.packetSize + MAX_RTP_HEADER_SIZE;
    expectedPayloadSize = StreamConfig.packetSize - sizeof(NV_VIDEO_PACKET);
    delivered = 0;
    expectedFrameNumber = 1;
    expectedHostProcessingLatency = 0xaa55;
    expectedSourceId = sourceIdSupported ? 0xc37a : 0;
    SunshineFeatureFlags = sourceIdSupported ? LI_FF_SOURCE_FRAME_ID_V1 : 0;
    NegotiatedVideoFormat = codec;
    StreamConfig.fps = 60;
    VideoCallbacks.capabilities = CAPABILITY_DIRECT_SUBMIT;
    VideoCallbacks.submitDecodeUnit = submitDecodeUnit;
    initializeVideoDepacketizer(StreamConfig.packetSize);
    const int padding = codec == VIDEO_FORMAT_AV1_MAIN8 ? 7 : 0;
    const int frameBytes = expectedPayloadSize * 4 - padding;
    unsigned char* framed = calloc(1, expectedPayloadSize * 4);
    framed[0] = 1;
    framed[1] = 0x55;
    framed[2] = 0xaa;
    framed[6] = 0x7a;
    framed[7] = 0xc3;
    framed[3] = 2; // IDR
    framed[4] = (unsigned char)((expectedPayloadSize - padding) & 0xff);
    framed[5] = (unsigned char)((expectedPayloadSize - padding) >> 8);
    for (int i = 8; i < frameBytes; ++i) framed[i] = (unsigned char)(1 + i % 253);
    if (codec == VIDEO_FORMAT_H265) {
        // VPS, SPS, PPS and IDR framing exercises the real HEVC NAL splitter. Codec payload
        // contents are opaque here: the contract is exact bytes delivered to MediaCodec.
        const unsigned char headers[] = {
            0,0,0,1,64,1,128, 0,0,0,1,66,1,128, 0,0,0,1,68,1,128, 0,0,0,1,38,1,128
        };
        memcpy(framed + 8, headers, sizeof(headers));
    }
    expectedFrame = framed + 8;
    expectedFrameSize = frameBytes - 8;
    RTP_VIDEO_QUEUE queue;
    RtpvInitializeQueue(&queue);
    reed_solomon* rs = reed_solomon_new(4, 1);
    assert(rs);
    unsigned char* shards[5];
    for (int i = 0; i < 5; ++i) {
        shards[i] = calloc(1, RtpvQueueEntryOffset(shardSize) + sizeof(RTPV_QUEUE_ENTRY));
        assert(shards[i]);
        if (i < 4) {
            PNV_VIDEO_PACKET video = (PNV_VIDEO_PACKET)(shards[i] + MAX_RTP_HEADER_SIZE);
            video->streamPacketIndex = (unsigned int)i << 8;
            video->flags = FLAG_CONTAINS_PIC_DATA | (i == 0 ? FLAG_SOF : 0) | (i == 3 ? FLAG_EOF : 0);
            memcpy(video + 1, framed + i * expectedPayloadSize, expectedPayloadSize);
        }
    }
    assert(reed_solomon_encode(rs, shards, 5, shardSize) == 0);
    // Just like the host, initialize RTP and FEC routing fields after parity encoding.
    for (int i = 0; i < 5; ++i) {
        PRTP_PACKET rtp = (PRTP_PACKET)shards[i];
        rtp->header = 0x80 | FLAG_EXTENSION;
        rtp->sequenceNumber = BE16((uint16_t)i);
        rtp->timestamp = BE32(9000);
        PNV_VIDEO_PACKET video = (PNV_VIDEO_PACKET)(shards[i] + MAX_RTP_HEADER_SIZE);
        video->frameIndex = 1;
        video->multiFecBlocks = 0;
        video->fecInfo = ((unsigned int)i << 12) | (4U << 22) | (25U << 4);
    }
    // An interior loss is essential: zero-padding a recovered *last* fragment can be trimmed
    // by AV1/Annex-B, whereas padding this fragment changes the middle of the encoded frame.
    free(shards[lostIndex]);
    PPLT_CRYPTO_CONTEXT encrypt = PltCreateCryptoContext();
    PPLT_CRYPTO_CONTEXT decrypt = PltCreateCryptoContext();
    assert(encrypt && decrypt);
    for (int i = 0; i < 5; ++i) {
        if (i == lostIndex) continue;
        const int encryptedSize = shardSize + sizeof(ENC_VIDEO_HEADER);
        unsigned char* encrypted = calloc(1, encryptedSize);
        PENC_VIDEO_HEADER prefix = (PENC_VIDEO_HEADER)encrypted;
        prefix->iv[0] = (unsigned char)i;
        prefix->iv[11] = 'V';
        prefix->frameNumber = LE32(1);
        int encryptedBytes = 0;
        assert(PltEncryptMessage(encrypt, ALGORITHM_AES_GCM, 0,
                (unsigned char*)StreamConfig.remoteInputAesKey, sizeof(StreamConfig.remoteInputAesKey),
                prefix->iv, sizeof(prefix->iv), prefix->tag, sizeof(prefix->tag),
                shards[i], shardSize, encrypted + sizeof(*prefix), &encryptedBytes));
        assert(encryptedBytes + (int)sizeof(*prefix) == maximum + MAX_RTP_HEADER_SIZE + 32);
        free(shards[i]);
        unsigned char* clear = calloc(1, RtpvQueueEntryOffset(shardSize) + sizeof(RTPV_QUEUE_ENTRY));
        int clearBytes = 0;
        assert(PltDecryptMessage(decrypt, ALGORITHM_AES_GCM, 0,
                (unsigned char*)StreamConfig.remoteInputAesKey, sizeof(StreamConfig.remoteInputAesKey),
                prefix->iv, sizeof(prefix->iv), prefix->tag, sizeof(prefix->tag),
                encrypted + sizeof(*prefix), encryptedBytes, clear, &clearBytes));
        assert(clearBytes == shardSize);
        free(encrypted);
        PRTP_PACKET rtp = (PRTP_PACKET)clear;
        rtp->sequenceNumber = BE16(rtp->sequenceNumber);
        rtp->timestamp = BE32(rtp->timestamp);
        PRTPV_QUEUE_ENTRY entry = (PRTPV_QUEUE_ENTRY)(clear + RtpvQueueEntryOffset(shardSize));
        assert((uintptr_t)entry % _Alignof(RTPV_QUEUE_ENTRY) == 0);
        assert(RtpvAddPacket(&queue, rtp, clearBytes, entry) == RTPF_RET_QUEUED);
    }
    assert(delivered == 1);
    assert(LiGetVideoFramesReceived() == 1 && LiGetVideoFrameGaps() == 0);
    RtpvCleanupQueue(&queue);
    reed_solomon_release(rs);
    destroyVideoDepacketizer();
    PltDestroyCryptoContext(encrypt);
    PltDestroyCryptoContext(decrypt);
    free(framed);
}

// Exercise the real depacketizer independently of FEC padding, which would mask
// truncated headers. Every call owns one complete packet and drains it synchronously.
static void deliverHeaderFrame(int frameNumber, uint8_t marker, int headerLength,
                               uint16_t sourceId, uint16_t latency, bool valid,
                               uint16_t expectedId) {
    static unsigned char payload[] = {0x12, 0x34, 0x56};
    const int payloadLength = valid ? (int)sizeof(payload) : 0;
    const int packetLength = MAX_RTP_HEADER_SIZE + sizeof(NV_VIDEO_PACKET) + headerLength + payloadLength;
    unsigned char* packet = calloc(1, RtpvQueueEntryOffset(packetLength) + sizeof(RTPV_QUEUE_ENTRY));
    assert(packet);
    PRTP_PACKET rtp = (PRTP_PACKET)packet;
    rtp->header = 0x80 | FLAG_EXTENSION;
    PNV_VIDEO_PACKET video = (PNV_VIDEO_PACKET)(packet + MAX_RTP_HEADER_SIZE);
    video->streamPacketIndex = (uint32_t)(frameNumber - 1) << 8;
    video->frameIndex = frameNumber;
    video->flags = FLAG_CONTAINS_PIC_DATA | FLAG_SOF | FLAG_EOF;
    unsigned char* header = (unsigned char*)(video + 1);
    if (headerLength >= 1) header[0] = marker;
    if (headerLength >= 3) {
        header[1] = latency & 0xff;
        header[2] = latency >> 8;
    }
    if (headerLength >= 4) header[3] = 2; // IDR lets each recovery stand alone.
    if (headerLength >= 6) {
        header[4] = (headerLength + payloadLength) & 0xff;
        header[5] = (headerLength + payloadLength) >> 8;
    }
    if (headerLength >= 8) {
        header[6] = sourceId & 0xff;
        header[7] = sourceId >> 8;
    }
    if (payloadLength) memcpy(header + headerLength, payload, payloadLength);
    PRTPV_QUEUE_ENTRY entry = (PRTPV_QUEUE_ENTRY)(packet + RtpvQueueEntryOffset(packetLength));
    entry->packet = rtp;
    entry->length = packetLength;
    entry->receiveTimeMs = 100 + frameNumber;
    entry->presentationTimeMs = frameNumber;
    expectedFrame = payload;
    expectedFrameSize = sizeof(payload);
    expectedFrameNumber = frameNumber;
    expectedHostProcessingLatency = IS_SUNSHINE() ? latency : 0;
    expectedSourceId = expectedId;
    int previousDelivered = delivered;
    int previousIdrRequests = idrRequests;
    queueRtpPacket(entry);
    assert(delivered == previousDelivered + (valid ? 1 : 0));
    if (!valid) assert(idrRequests > previousIdrRequests);
}

static void sourceIdentityHeaders(void) {
    NegotiatedVideoFormat = VIDEO_FORMAT_AV1_MAIN8;
    StreamConfig.fps = 60;
    VideoCallbacks.capabilities = CAPABILITY_DIRECT_SUBMIT;
    VideoCallbacks.submitDecodeUnit = submitDecodeUnit;
    SunshineFeatureFlags = LI_FF_SOURCE_FRAME_ID_V1;
    initializeVideoDepacketizer(1392);
    int frameNumber = 1;
    deliverHeaderFrame(frameNumber++, 0x01, 8, 0x1234, 91, true, 0x1234);
    deliverHeaderFrame(frameNumber++, 0x01, 8, 0x1234, 92, true, 0x1234);
    // Unknown identity and omitted latency must not inherit the preceding frame.
    deliverHeaderFrame(frameNumber++, 0x01, 8, 0, 0, true, 0);
    SunshineFeatureFlags = 0;
    deliverHeaderFrame(frameNumber++, 0x01, 8, 0x5678, 93, true, 0);
    SunshineFeatureFlags = LI_FF_SOURCE_FRAME_ID_V1;
    deliverHeaderFrame(frameNumber++, 0x81, 44, 0x5678, 94, true, 0);
    AppVersionQuad[3] = 0; // GFE reserved bytes never gain Sunshine semantics.
    deliverHeaderFrame(frameNumber++, 0x01, 8, 0x5678, 95, true, 0);
    AppVersionQuad[3] = -1;
    deliverHeaderFrame(frameNumber++, 0x01, 8, UINT16_MAX, 96, true, UINT16_MAX);

    for (int length = 0; length < 8; ++length) {
        deliverHeaderFrame(frameNumber++, 0x01, length, 0x9999, 97, false, 0);
        deliverHeaderFrame(frameNumber++, 0x01, 8, 0, 0, true, 0);
    }
    deliverHeaderFrame(frameNumber++, 0x81, 8, 0x9999, 97, false, 0);
    deliverHeaderFrame(frameNumber++, 0x01, 8, 0x4321, 98, true, 0x4321);
    deliverHeaderFrame(frameNumber++, 0x21, 44, 0x9999, 97, false, 0);
    deliverHeaderFrame(frameNumber++, 0x01, 8, 0xabcd, 99, true, 0xabcd);
    destroyVideoDepacketizer();

    // A fresh legacy-host session must not retain a previous session's identity.
    SunshineFeatureFlags = 0;
    initializeVideoDepacketizer(1392);
    deliverHeaderFrame(1, 0x01, 8, 0xabcd, 0, true, 0);
    destroyVideoDepacketizer();
}

// One short-header frame through the real RTP queue, depacketizer and bounded
// decoder queue. No delivery occurs until the test explicitly consumes a frame.
static void offerVideoPayload(PRTP_VIDEO_QUEUE queue, int number, bool keyframe,
                              const uint8_t* payload, int length) {
    const int size = MAX_RTP_HEADER_SIZE + sizeof(NV_VIDEO_PACKET) + 8 + length;
    unsigned char* bytes = calloc(1, RtpvQueueEntryOffset(size) + sizeof(RTPV_QUEUE_ENTRY));
    assert(bytes);
    PRTP_PACKET rtp = (PRTP_PACKET)bytes;
    rtp->header = 0x80 | FLAG_EXTENSION;
    rtp->sequenceNumber = (uint16_t)(number - 1);
    rtp->timestamp = number * 1000;
    PNV_VIDEO_PACKET packet = (PNV_VIDEO_PACKET)(bytes + MAX_RTP_HEADER_SIZE);
    packet->frameIndex = LE32(number);
    packet->streamPacketIndex = LE32((uint32_t)(number - 1) << 8);
    packet->flags = FLAG_SOF | FLAG_EOF | FLAG_CONTAINS_PIC_DATA;
    packet->fecInfo = LE32(1U << 22);
    unsigned char* header = (unsigned char*)(packet + 1);
    header[0] = 1;
    header[3] = keyframe ? 2 : 1;
    header[4] = 8 + length;
    memcpy(header + 8, payload, length);
    expectedFrameNumber = number;
    PRTPV_QUEUE_ENTRY entry = (PRTPV_QUEUE_ENTRY)(bytes + RtpvQueueEntryOffset(size));
    assert(RtpvAddPacket(queue, rtp, size, entry) == RTPF_RET_QUEUED);
}

static void offerVideoFrame(PRTP_VIDEO_QUEUE queue, int number, bool keyframe) {
    static const uint8_t av1[] = {0x12, 0, 0};
    static const uint8_t avcIdr[] = {0,0,0,1,0x67,1, 0,0,0,1,0x68,1, 0,0,0,1,0x65,1};
    static const uint8_t avcP[] = {0,0,0,1,0x41,1};
    static const uint8_t hevcIdr[] = {
        0,0,0,1,64,1,128, 0,0,0,1,66,1,128, 0,0,0,1,68,1,128, 0,0,0,1,38,1,128
    };
    static const uint8_t hevcP[] = {0,0,0,1,2,1,128};
    if (NegotiatedVideoFormat == VIDEO_FORMAT_H265) {
        offerVideoPayload(queue, number, keyframe, keyframe ? hevcIdr : hevcP,
                          keyframe ? sizeof(hevcIdr) : sizeof(hevcP));
    }
    else if (NegotiatedVideoFormat == VIDEO_FORMAT_H264) {
        offerVideoPayload(queue, number, keyframe, keyframe ? avcIdr : avcP,
                          keyframe ? sizeof(avcIdr) : sizeof(avcP));
    }
    else {
        offerVideoPayload(queue, number, keyframe, av1, sizeof(av1));
    }
}

static void consumeVideoFrame(int number, int status) {
    VIDEO_FRAME_HANDLE handle;
    PDECODE_UNIT frame;
    assert(LiPollNextVideoFrame(&handle, &frame));
    assert(frame->frameNumber == number);
    LiCompleteVideoFrame(handle, status);
}

static void startBufferedVideo(PRTP_VIDEO_QUEUE queue, int fps, int codec) {
    StreamConfig.fps = fps;
    StreamConfig.packetSize = 1392;
    VideoCallbacks.capabilities = 0;
    NegotiatedVideoFormat = codec;
    initializeVideoDepacketizer(StreamConfig.packetSize);
    RtpvInitializeQueue(queue);
    offerVideoFrame(queue, 1, true);
    consumeVideoFrame(1, DR_OK);
}

static void stopBufferedVideo(PRTP_VIDEO_QUEUE queue) {
    stopVideoDepacketizer();
    RtpvCleanupQueue(queue);
    destroyVideoDepacketizer();
}

static int burstLogs;
static void countBurstLogs(const char* format, ...) {
    if (strstr(format, "Video decode burst")) ++burstLogs;
}

static void decodeQueueBurst(int codec) {
    RTP_VIDEO_QUEUE queue;
    startBufferedVideo(&queue, 90, codec);
    int before = idrRequests;
    burstLogs = 0;
    ListenerCallbacks.logMessage = countBurstLogs;
    // Simulate a previously drained stream, then eleven complete frames
    // delivered in 10 ms after a 110 ms interruption. No consumer until then.
    nowMs += 110;
    for (int i = 2; i <= 12; i++, nowMs++) offerVideoFrame(&queue, i, false);
    fprintf(stderr, "%s 90 FPS, 110 ms gap, 11-frame burst: queued=%d dropped=%u IDR requests=%d\n",
            codec == VIDEO_FORMAT_H265 ? "HEVC" : "AV1", LiGetPendingVideoFrames(),
            LiGetVideoDecoderDroppedFrames(), idrRequests - before);
    assert(LiGetPendingVideoFrames() == 11 && idrRequests == before);
    assert(LiGetVideoDecoderDroppedFrames() == 0 && LiGetVideoFrameGaps() == 0);
    for (int i = 2; i <= 12; i++) consumeVideoFrame(i, DR_OK);
    // A genuine decoder stall after catch-up still overflows on frame eight.
    for (int i = 13; i <= 20; i++) {
        nowMs += 11;
        offerVideoFrame(&queue, i, false);
    }
    assert(idrRequests == before + 1 && LiGetVideoDecoderDroppedFrames() == 8);
    assert(burstLogs == 1);
    ListenerCallbacks.logMessage = NULL;
    stopBufferedVideo(&queue);
}

static void decodeBurstCap(int fps, int cap) {
    RTP_VIDEO_QUEUE queue;
    startBufferedVideo(&queue, 30, VIDEO_FORMAT_AV1_MAIN8);
    int before = idrRequests;
    LiSetVideoDecoderFrameRate(fps);
    nowMs += 100;
    for (int i = 2; i <= cap + 1; i++) offerVideoFrame(&queue, i, false);
    assert(LiGetPendingVideoFrames() == cap && idrRequests == before);
    offerVideoFrame(&queue, cap + 2, false);
    assert(!LiGetPendingVideoFrames() && idrRequests == before + 1);
    assert(LiGetVideoDecoderDroppedFrames() == (uint32_t)cap + 1);
    stopBufferedVideo(&queue);
}

static void decodeBurstGuards(void) {
    RTP_VIDEO_QUEUE queue;
    startBufferedVideo(&queue, 90, VIDEO_FORMAT_AV1_MAIN8);
    int before = idrRequests;
    // A new gap cannot admit another frame over old queued references.
    for (int i = 2; i <= 8; i++) offerVideoFrame(&queue, i, false);
    nowMs += 110;
    offerVideoFrame(&queue, 9, false);
    assert(idrRequests == before + 1 && LiGetVideoDecoderDroppedFrames() == 8);
    stopBufferedVideo(&queue);

    startBufferedVideo(&queue, 90, VIDEO_FORMAT_AV1_MAIN8);
    nowMs += 110;
    for (int i = 2; i <= 12; i++, nowMs++) offerVideoFrame(&queue, i, false);
    consumeVideoFrame(2, DR_OK);
    consumeVideoFrame(3, DR_OK);
    // Still below the former high-water mark. Even though the head is
    // only 34 ms old, the burst window itself expired at 35 ms.
    nowMs += 25;
    offerVideoFrame(&queue, 13, false);
    assert(idrRequests == before + 2 && LiGetVideoDecoderDroppedFrames() == 10);
    stopBufferedVideo(&queue);

    startBufferedVideo(&queue, 90, VIDEO_FORMAT_AV1_MAIN8);
    nowMs += 110;
    for (int i = 2; i <= 12; i++) offerVideoFrame(&queue, i, false);
    stopVideoDepacketizer();
    offerVideoFrame(&queue, 13, false);
    assert(idrRequests == before + 2 && LiGetPendingVideoFrames() == 11);
    RtpvCleanupQueue(&queue);
    destroyVideoDepacketizer();
}

static void fullQueueRestart(int codec) {
    RTP_VIDEO_QUEUE queue;
    startBufferedVideo(&queue, 90, codec);
    int before = idrRequests;
    for (int i = 2; i <= 8; i++) offerVideoFrame(&queue, i, false);
    offerVideoFrame(&queue, 9, true);
    assert(LiGetPendingVideoFrames() == 1 && idrRequests == before);
    assert(LiGetVideoDecoderDroppedFrames() == 7);
    offerVideoFrame(&queue, 10, false);
    consumeVideoFrame(9, DR_OK);
    consumeVideoFrame(10, DR_OK);
    assert(LiGetVideoFramesReceived() == 10 && LiGetVideoFrameGaps() == 0);
    if (codec == VIDEO_FORMAT_H265) {
        // A CRA has the same general IDR label in the depacketizer, but
        // leading pictures can depend on old references. Keep recovery safe.
        const uint8_t cra[] = {
            0,0,0,1,64,1,128, 0,0,0,1,66,1,128, 0,0,0,1,68,1,128, 0,0,0,1,42,1,128
        };
        for (int i = 11; i <= 17; i++) offerVideoFrame(&queue, i, false);
        offerVideoPayload(&queue, 18, true, cra, sizeof(cra));
        assert(!LiGetPendingVideoFrames() && idrRequests == before + 1);
        assert(LiGetVideoDecoderDroppedFrames() == 15);
        // With genuine burst headroom the same CRA may follow the intact
        // references, but must not evict them as an IDR would.
        offerVideoFrame(&queue, 19, true);
        consumeVideoFrame(19, DR_OK);
        nowMs += 100;
        for (int i = 20; i <= 26; i++) offerVideoFrame(&queue, i, false);
        offerVideoPayload(&queue, 27, true, cra, sizeof(cra));
        assert(LiGetPendingVideoFrames() == 8 && idrRequests == before + 1);
        assert(LiGetVideoDecoderDroppedFrames() == 15);
        for (int i = 20; i <= 27; i++) consumeVideoFrame(i, DR_OK);
    }
    stopBufferedVideo(&queue);
}

static void liveDecoderCapacity(void) {
    RTP_VIDEO_QUEUE queue;
    startBufferedVideo(&queue, 30, VIDEO_FORMAT_AV1_MAIN8);
    int before = idrRequests;
    // Upshift a running 30 FPS session. Seven reassembled frames now fit at 90 FPS.
    LiSetVideoDecoderFrameRate(90);
    LiSetVideoDecoderFrameRate(0);
    for (int i = 2; i <= 8; i++) offerVideoFrame(&queue, i, false);
    assert(LiGetPendingVideoFrames() == 7 && idrRequests == before);
    // Downshift with six frames pending. Keep all references, then drain below
    // three frames. The *next* stall must use the smaller bound.
    consumeVideoFrame(2, DR_OK);
    LiSetVideoDecoderFrameRate(30);
    offerVideoFrame(&queue, 9, false);
    assert(LiGetPendingVideoFrames() == 7 && idrRequests == before);
    for (int i = 3; i <= 7; i++) consumeVideoFrame(i, DR_OK);
    offerVideoFrame(&queue, 10, false);
    assert(LiGetPendingVideoFrames() == 3 && idrRequests == before);
    offerVideoFrame(&queue, 11, false);
    assert(LiGetPendingVideoFrames() == 0 && idrRequests == before + 1);
    assert(LiGetVideoDecoderDroppedFrames() == 4);
    offerVideoFrame(&queue, 12, false);
    assert(LiGetVideoDecoderDroppedFrames() == 5 && LiGetPendingVideoFrames() == 0);
    offerVideoFrame(&queue, 13, true);
    consumeVideoFrame(13, DR_OK);
    assert(LiGetVideoFramesReceived() == 13 && LiGetVideoFrameGaps() == 0);
    // A missing frame before FEC completion is a transport gap. A complete
    // frame waiting on network loss recovery is not a decoder overflow.
    offerVideoFrame(&queue, 15, false);
    offerVideoFrame(&queue, 16, true);
    assert(LiGetVideoFramesReceived() == 15 && LiGetVideoFrameGaps() == 1);
    assert(LiGetVideoDecoderDroppedFrames() == 5);
    offerVideoFrame(&queue, 17, false);
    consumeVideoFrame(16, DR_NEED_IDR);
    assert(LiGetVideoDecoderDroppedFrames() == 6 && LiGetPendingVideoFrames() == 0);
    offerVideoFrame(&queue, 18, false);
    offerVideoFrame(&queue, 19, true);
    consumeVideoFrame(19, DR_OK);
    assert(LiGetVideoDecoderDroppedFrames() == 7 && LiGetVideoFrameGaps() == 1);
    stopVideoDepacketizer();
    RtpvCleanupQueue(&queue);
    destroyVideoDepacketizer();
    // ACKs late in teardown touch no queue storage, and cannot pin the next session.
    LiSetVideoDecoderFrameRate(90);
    initializeVideoDepacketizer(StreamConfig.packetSize);
    RtpvInitializeQueue(&queue);
    assert(!LiGetVideoFramesReceived() && !LiGetVideoFrameGaps() && !LiGetVideoDecoderDroppedFrames());
    for (int i = 1; i <= 4; i++) offerVideoFrame(&queue, i, i == 1);
    assert(LiGetVideoDecoderDroppedFrames() == 4 && !LiGetPendingVideoFrames());
    stopVideoDepacketizer();
    RtpvCleanupQueue(&queue);
    destroyVideoDepacketizer();
}

static void receiveDeadlines(void) {
    VIDEO_RECEIVE_TIMING idle = { 0 };
    idle.startMs = 123;
    // Empty polls and rejected datagrams do not count as accepted traffic.
    assert(videoReceiveTimeout(&idle, 10122) == 0);
    assert(videoReceiveTimeout(&idle, 10123) == ML_ERROR_NO_VIDEO_TRAFFIC);
    VIDEO_RECEIVE_TIMING partial = { 0 };
    videoPacketAccepted(&partial, 9000);
    assert(videoReceiveTimeout(&partial, 18999) == 0);
    assert(videoReceiveTimeout(&partial, 19000) == ML_ERROR_NO_VIDEO_TRAFFIC);
    // A trickle of valid fragments cannot keep startup alive forever.
    VIDEO_RECEIVE_TIMING trickle = partial;
    videoPacketAccepted(&trickle, 18000);
    assert(videoReceiveTimeout(&trickle, 19000) == ML_ERROR_NO_VIDEO_FRAME);
    VIDEO_RECEIVE_TIMING streaming = trickle;
    streaming.receivedKeyFrame = true;
    assert(videoReceiveTimeout(&streaming, 19000) == 0);
    videoPacketAccepted(&streaming, 25789);
    assert(videoReceiveTimeout(&streaming, 35788) == 0);
    assert(videoReceiveTimeout(&streaming, 35789) == ML_ERROR_NO_VIDEO_TRAFFIC);
}

static void wrappedTransportCounters(void) {
    initializeVideoDepacketizer(1392);
    recordReassembledVideoFrame(UINT32_MAX - 1);
    recordReassembledVideoFrame(0);
    recordReassembledVideoFrame(1);
    assert(LiGetVideoFramesReceived() == 3 && LiGetVideoFrameGaps() == 1);
    assert(LiGetVideoDecoderDroppedFrames() == 0);
    destroyVideoDepacketizer();
}

int main(void) {
    assert(LI_FF_SOURCE_FRAME_ID_V1 == 0x10000000);
    assert(ML_FF_SOURCE_FRAME_ID_V1 == 0x10);
    int selected = 1392;
    assert(parseVideoPacketSizeMaximum("a=x-ss-general.featureFlags:0\r\n", &selected) && selected == 0);
    assert(parseVideoPacketSizeMaximum("a=x-ss-video[0].maxPacketSize:2000\n", &selected) && selected == 2000);
    const char* invalid[] = {"0", "199", "65460", "4294967297", "-1", "1346bad", "", "+1346"};
    for (unsigned int i = 0; i < sizeof(invalid) / sizeof(invalid[0]); ++i) {
        char sdp[100];
        snprintf(sdp, sizeof(sdp), "a=x-ss-video[0].maxPacketSize:%s\r\n", invalid[i]);
        selected = 1392;
        assert(!parseVideoPacketSizeMaximum(sdp, &selected) && selected == 1392);
    }
    assert(!parseVideoPacketSizeMaximum("a=x-ss-video[0].maxPacketSize:1346\na=x-ss-video[0].maxPacketSize:1000\n", &selected));
    // Original Sunshine/Apollo omit the optional maximum: preserve their LAN/WAN sizes
    // exactly, both with client-selected encryption and host-forced encryption.
    const int budgets[] = {1392, 1024, 1184};
    for (unsigned int i = 0; i < sizeof(budgets) / sizeof(budgets[0]); ++i) {
        announcePacketSize("a=x-ss-general.featureFlags:0\r\n", budgets[i], false, false, budgets[i]);
        announcePacketSize("", budgets[i], true, false, budgets[i] - 32);
        announcePacketSize("", budgets[i], true, true, budgets[i] - 32);
        announcePacketSize("a=x-ss-video[0].maxPacketSize:2000\n", budgets[i], true, false, budgets[i] - 32);
    }
    announcePacketSize("a=x-ss-video[0].maxPacketSize:1346\n", 1392, true, true, 1346);
    announcePacketSize("a=x-ss-video[0].maxPacketSize:1346\n", 1024, true, false, 992);
    announcePacketSize("a=x-ss-video[0].maxPacketSize:200\n", 1024, true, false, 200);
    AppVersionQuad[3] = 0; // GFE also retains its original packet size with no extension.
    announcePacketSize("", 1392, false, false, 1392);
    AppVersionQuad[3] = -1;
    const int caps[] = {1346, 200, 1392};
    const int losses[] = {0, 1, 3};
    const int codecs[] = {VIDEO_FORMAT_H265, VIDEO_FORMAT_AV1_MAIN8};
    for (unsigned int c = 0; c < sizeof(caps) / sizeof(caps[0]); ++c)
        for (unsigned int l = 0; l < sizeof(losses) / sizeof(losses[0]); ++l)
            for (unsigned int v = 0; v < sizeof(codecs) / sizeof(codecs[0]); ++v)
                for (int supported = 0; supported < 2; ++supported)
                    recoverPacket(caps[c], losses[l], codecs[v], supported != 0);
    sourceIdentityHeaders();
    liveDecoderCapacity();
    decodeQueueBurst(VIDEO_FORMAT_AV1_MAIN8);
    decodeQueueBurst(VIDEO_FORMAT_H265);
    decodeBurstCap(59940, 9);
    decodeBurstCap(90, 14);
    decodeBurstCap(120, 16);
    decodeBurstGuards();
    fullQueueRestart(VIDEO_FORMAT_AV1_MAIN8);
    fullQueueRestart(VIDEO_FORMAT_H264);
    fullQueueRestart(VIDEO_FORMAT_H265);
    receiveDeadlines();
    wrappedTransportCounters();
    authoredHapticsSdpNegotiation();
    return 0;
}
