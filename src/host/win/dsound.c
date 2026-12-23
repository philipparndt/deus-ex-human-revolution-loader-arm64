// DirectSound 8 on CoreAudio: a software mixer.
//
// Sound buffers keep their data in guest memory. An AudioQueue asks for
// 44.1 kHz stereo; its callback mixes every playing buffer (8 or 16 bit, mono
// or stereo, any rate: linear interpolation) with its volume and pan and moves
// the play cursors, so GetCurrentPosition follows what is heard. The 3D
// interfaces accept everything and do nothing (Invisible War positions its
// sounds itself with volume and pan).
#include "com.h"

#include "../gmem.h"

#include <AudioToolbox/AudioToolbox.h>
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define DSERR_INVALIDPARAM 0x80070057u
#define DSBCAPS_PRIMARYBUFFER 1u
#define DSBPLAY_LOOPING 1u
#define DSBSTATUS_PLAYING 1u
#define DSBSTATUS_LOOPING 4u
#define OUT_RATE 44100
#define OUT_FRAMES 512 // per queue buffer (12 ms)

struct ds_buffer {
    uint32_t flags, bytes;
    gaddr_t data;
    uint8_t fmt[18]; // WAVEFORMATEX
    uint32_t channels, bits, align, frames;
    bool playing, looping;
    double pos;      // play cursor in frames (moved by the mixer)
    int32_t volume, pan; // 1/100 dB
    float gain_l, gain_r;
    uint32_t freq;
    struct ds_buffer *next;
};

// The mixer's list of buffers; the lock also covers their fields while they are in it.
static pthread_mutex_t mix_lock = PTHREAD_MUTEX_INITIALIZER;
static struct ds_buffer *buffers;
static AudioQueueRef queue;

static float sample(const struct ds_buffer *b, const uint8_t *data, uint32_t frame, uint32_t ch) {
    if (ch >= b->channels) ch = 0;
    const uint8_t *p = data + (size_t)frame * b->align + ch * (b->bits / 8);
    if (b->bits == 8) return ((float)*p - 128.0f) / 128.0f;
    int16_t v;
    memcpy(&v, p, 2);
    return (float)v / 32768.0f;
}

static void mix(float *out, uint32_t n) {
    memset(out, 0, sizeof(float) * 2 * n);
    pthread_mutex_lock(&mix_lock);
    for (struct ds_buffer *b = buffers; b; b = b->next) {
        if (!b->playing || !b->frames || !b->data) continue;
        const uint8_t *data = g2h(b->data);
        double step = (double)b->freq / OUT_RATE;
        for (uint32_t i = 0; i < n; i++) {
            if (b->pos >= b->frames) {
                if (!b->looping) {
                    b->playing = false;
                    b->pos = 0;
                    break;
                }
                b->pos = fmod(b->pos, b->frames);
            }
            uint32_t f0 = (uint32_t)b->pos, f1 = f0 + 1;
            if (f1 >= b->frames) f1 = b->looping ? 0 : f0;
            float t = (float)(b->pos - f0);
            float l = sample(b, data, f0, 0) * (1 - t) + sample(b, data, f1, 0) * t;
            float rr = b->channels > 1 ? sample(b, data, f0, 1) * (1 - t) + sample(b, data, f1, 1) * t : l;
            out[2 * i] += l * b->gain_l;
            out[2 * i + 1] += rr * b->gain_r;
            b->pos += step;
        }
    }
    pthread_mutex_unlock(&mix_lock);
    for (uint32_t i = 0; i < 2 * n; i++) {
        if (out[i] > 1.0f) out[i] = 1.0f;
        else if (out[i] < -1.0f) out[i] = -1.0f;
    }
}

static void queue_cb(void *user, AudioQueueRef q, AudioQueueBufferRef buf) {
    (void)user;
    mix(buf->mAudioData, OUT_FRAMES);
    buf->mAudioDataByteSize = OUT_FRAMES * 2 * sizeof(float);
    // Tests: DXH_DSOUND_DUMP=<file> gets the mix (raw 32 bit float stereo), DXH_DSOUND_MUTE=1 keeps it off the speakers.
    static FILE *dump;
    static int mute = -1;
    if (mute < 0) {
        mute = getenv("DXH_DSOUND_MUTE") && atoi(getenv("DXH_DSOUND_MUTE")) > 0;
        if (getenv("DXH_DSOUND_DUMP")) dump = fopen(getenv("DXH_DSOUND_DUMP"), "ab");
    }
    if (dump) fwrite(buf->mAudioData, sizeof(float), OUT_FRAMES * 2, dump);
    if (mute) memset(buf->mAudioData, 0, OUT_FRAMES * 2 * sizeof(float));
    AudioQueueEnqueueBuffer(q, buf, 0, NULL);
}

static void start_output(void) {
    static bool tried;
    if (tried) return;
    tried = true;
    if (getenv("DXH_DSOUND_OFF")) return; // test: no output, cursors stand still
    AudioStreamBasicDescription d = {.mSampleRate = OUT_RATE, .mFormatID = kAudioFormatLinearPCM,
                                     .mFormatFlags = kAudioFormatFlagIsFloat | kAudioFormatFlagIsPacked,
                                     .mBytesPerPacket = 8, .mFramesPerPacket = 1, .mBytesPerFrame = 8,
                                     .mChannelsPerFrame = 2, .mBitsPerChannel = 32};
    OSStatus st = AudioQueueNewOutput(&d, queue_cb, NULL, NULL, NULL, 0, &queue);
    if (st) {
        LOGE("dsound: no audio output (AudioQueueNewOutput %d): cursors will not move", (int)st);
        return;
    }
    for (int i = 0; i < 3; i++) {
        AudioQueueBufferRef b;
        AudioQueueAllocateBuffer(queue, OUT_FRAMES * 2 * sizeof(float), &b);
        memset(b->mAudioData, 0, OUT_FRAMES * 2 * sizeof(float));
        b->mAudioDataByteSize = OUT_FRAMES * 2 * sizeof(float);
        AudioQueueEnqueueBuffer(queue, b, 0, NULL);
    }
    st = AudioQueueStart(queue, NULL);
    if (st) LOGE("dsound: AudioQueueStart failed (%d)", (int)st);
    else LOGI("dsound: mixing to the default output, %d Hz stereo", OUT_RATE);
}

// Volume and pan in 1/100 dB: pan < 0 lowers the right channel, pan > 0 the left one.
static void update_gain(struct ds_buffer *b) {
    float g = b->volume <= -10000 ? 0.0f : powf(10.0f, (float)b->volume / 2000.0f);
    float l = b->pan > 0 ? powf(10.0f, (float)-b->pan / 2000.0f) : 1.0f;
    float rr = b->pan < 0 ? powf(10.0f, (float)b->pan / 2000.0f) : 1.0f;
    b->gain_l = g * l, b->gain_r = g * rr;
}

static uint32_t buf_pos(struct ds_buffer *b) {
    if (!b->frames) return 0;
    uint32_t f = (uint32_t)b->pos;
    return (f >= b->frames ? 0 : f) * b->align;
}

static void set_format(struct ds_buffer *b, gaddr_t wfx) {
    memcpy(b->fmt, g2h(wfx), 16);
    b->channels = gread16(wfx + 2);
    b->freq = gread32(wfx + 4);
    b->align = gread16(wfx + 12);
    b->bits = gread16(wfx + 14);
    if (!b->channels) b->channels = 1;
    if (b->bits != 8 && b->bits != 16) b->bits = 16;
    if (!b->align) b->align = b->channels * b->bits / 8;
    b->frames = b->bytes / b->align;
}

static struct com_iface IDirectSoundBuffer8, IDirectSound3DListener, IDirectSound3DBuffer, IKsPropertySet;

// QueryInterface(this, riid, out): the 3D and property set interfaces are
// objects of their own that accept everything.
static void dsb_query_interface(struct guest_regs *r) {
    uint32_t d1 = gread32(ARG(1));
    gaddr_t out = 0;
    switch (d1) {
    case 0x279afa84: out = com_new(&IDirectSound3DListener, NULL); break;
    case 0x279afa86: out = com_new(&IDirectSound3DBuffer, NULL); break;
    case 0x31efac30: out = com_new(&IKsPropertySet, NULL); break;
    case 0x279afa85: // IDirectSoundBuffer
    case 0x6825a449: // IDirectSoundBuffer8
        out = ARG(0);
        gwrite32(out + 4, gread32(out + 4) + 1);
        break;
    default: LOGI("dsound: buffer QueryInterface {%08x-...}: no such interface", d1);
    }
    gwrite32(ARG(2), out);
    RET(out ? S_OK : E_NOINTERFACE);
}
// GetCaps(this, DSBCAPS*)
static void dsb_get_caps(struct guest_regs *r) {
    struct ds_buffer *b = com_state(ARG(0));
    gwrite32(ARG(1) + 4, b->flags | 8); // DSBCAPS_LOCSOFTWARE
    gwrite32(ARG(1) + 8, b->bytes);
    gwrite32(ARG(1) + 12, 0);
    gwrite32(ARG(1) + 16, 0);
    RET(S_OK);
}
// GetCurrentPosition(this, play, write)
static void dsb_get_current_position(struct guest_regs *r) {
    struct ds_buffer *b = com_state(ARG(0));
    uint32_t p = buf_pos(b);
    if (ARG(1)) gwrite32(ARG(1), p);
    // the write cursor leads by about 20 ms
    if (ARG(2)) gwrite32(ARG(2), b->bytes ? (p + b->freq / 50 * b->align) % (b->frames * b->align) : 0);
    RET(S_OK);
}
// GetFormat(this, wfx, size, written)
static void dsb_get_format(struct guest_regs *r) {
    struct ds_buffer *b = com_state(ARG(0));
    uint32_t n = ARG(2) < 18 ? ARG(2) : 18;
    if (ARG(1)) memcpy(g2h(ARG(1)), b->fmt, n);
    if (ARG(3)) gwrite32(ARG(3), ARG(1) ? n : 18);
    RET(S_OK);
}
static void dsb_get_volume(struct guest_regs *r) {
    gwrite32(ARG(1), (uint32_t)((struct ds_buffer *)com_state(ARG(0)))->volume);
    RET(S_OK);
}
static void dsb_get_pan(struct guest_regs *r) {
    gwrite32(ARG(1), (uint32_t)((struct ds_buffer *)com_state(ARG(0)))->pan);
    RET(S_OK);
}
static void dsb_get_frequency(struct guest_regs *r) {
    gwrite32(ARG(1), ((struct ds_buffer *)com_state(ARG(0)))->freq);
    RET(S_OK);
}
static void dsb_get_status(struct guest_regs *r) {
    struct ds_buffer *b = com_state(ARG(0));
    gwrite32(ARG(1), b->playing ? DSBSTATUS_PLAYING | (b->looping ? DSBSTATUS_LOOPING : 0) : 0);
    RET(S_OK);
}
// Lock(this, offset, bytes, ptr1, bytes1, ptr2, bytes2, flags)
static void dsb_lock(struct guest_regs *r) {
    struct ds_buffer *b = com_state(ARG(0));
    uint32_t off = ARG(1), n = ARG(2), flags = ARG(7);
    if (!b->bytes) RET(DSERR_INVALIDPARAM);
    if (flags & 1) off = (buf_pos(b) + b->freq / 50 * b->align) % (b->frames * b->align); // DSBLOCK_FROMWRITECURSOR
    if (flags & 2) n = b->bytes;                                                          // DSBLOCK_ENTIREBUFFER
    if (off >= b->bytes || n > b->bytes) RET(DSERR_INVALIDPARAM);
    uint32_t first = n < b->bytes - off ? n : b->bytes - off;
    gwrite32(ARG(3), b->data + off);
    gwrite32(ARG(4), first);
    if (ARG(5)) gwrite32(ARG(5), n > first ? b->data : 0);
    if (ARG(6)) gwrite32(ARG(6), n - first);
    RET(S_OK);
}
// Play(this, reserved, priority, flags)
static void dsb_play(struct guest_regs *r) {
    struct ds_buffer *b = com_state(ARG(0));
    if (b->flags & DSBCAPS_PRIMARYBUFFER) RET(S_OK);
    start_output();
    pthread_mutex_lock(&mix_lock);
    b->playing = true;
    b->looping = ARG(3) & DSBPLAY_LOOPING;
    pthread_mutex_unlock(&mix_lock);
    RET(S_OK);
}
static void dsb_set_current_position(struct guest_regs *r) {
    struct ds_buffer *b = com_state(ARG(0));
    pthread_mutex_lock(&mix_lock);
    b->pos = b->frames ? (ARG(1) / b->align) % b->frames : 0;
    pthread_mutex_unlock(&mix_lock);
    RET(S_OK);
}
static void dsb_set_format(struct guest_regs *r) {
    struct ds_buffer *b = com_state(ARG(0));
    if (b->flags & DSBCAPS_PRIMARYBUFFER) memcpy(b->fmt, g2h(ARG(1)), 16); // the output keeps its own format
    RET(S_OK);
}
static void dsb_set_volume(struct guest_regs *r) {
    struct ds_buffer *b = com_state(ARG(0));
    pthread_mutex_lock(&mix_lock);
    b->volume = ARGI(1);
    update_gain(b);
    pthread_mutex_unlock(&mix_lock);
    RET(S_OK);
}
static void dsb_set_pan(struct guest_regs *r) {
    struct ds_buffer *b = com_state(ARG(0));
    pthread_mutex_lock(&mix_lock);
    b->pan = ARGI(1);
    update_gain(b);
    pthread_mutex_unlock(&mix_lock);
    RET(S_OK);
}
static void dsb_set_frequency(struct guest_regs *r) {
    struct ds_buffer *b = com_state(ARG(0));
    uint32_t f = ARG(1) ? ARG(1) : (uint32_t)(b->fmt[4] | b->fmt[5] << 8 | b->fmt[6] << 16 | (uint32_t)b->fmt[7] << 24);
    pthread_mutex_lock(&mix_lock);
    b->freq = f;
    pthread_mutex_unlock(&mix_lock);
    RET(S_OK);
}
static void dsb_stop(struct guest_regs *r) {
    struct ds_buffer *b = com_state(ARG(0));
    pthread_mutex_lock(&mix_lock);
    b->playing = false;
    pthread_mutex_unlock(&mix_lock);
    RET(S_OK);
}
static void dsb_release(struct guest_regs *r) {
    uint32_t n = gread32(ARG(0) + 4) - 1;
    gwrite32(ARG(0) + 4, n);
    if (!n) {
        struct ds_buffer *b = com_state(ARG(0));
        pthread_mutex_lock(&mix_lock);
        for (struct ds_buffer **p = &buffers; *p; p = &(*p)->next)
            if (*p == b) {
                *p = b->next;
                break;
            }
        pthread_mutex_unlock(&mix_lock);
        if (b->data) gheap_free(b->data);
        free(b);
        gheap_free(ARG(0));
    }
    RET(n);
}
static gaddr_t add_buffer(struct ds_buffer *b) {
    update_gain(b);
    pthread_mutex_lock(&mix_lock);
    b->next = buffers;
    buffers = b;
    pthread_mutex_unlock(&mix_lock);
    return com_new(&IDirectSoundBuffer8, b);
}

static const struct com_method dsb_methods[] = {
    {"QueryInterface", 3, dsb_query_interface, 0},
    {"AddRef", 1, com_add_ref, 0},
    {"Release", 1, dsb_release, 0},
    {"GetCaps", 2, dsb_get_caps, 0},
    {"GetCurrentPosition", 3, dsb_get_current_position, 0},
    {"GetFormat", 4, dsb_get_format, 0},
    {"GetVolume", 2, dsb_get_volume, 0},
    {"GetPan", 2, dsb_get_pan, 0},
    {"GetFrequency", 2, dsb_get_frequency, 0},
    {"GetStatus", 2, dsb_get_status, 0},
    {"Initialize", 3, NULL, S_OK},
    {"Lock", 8, dsb_lock, 0},
    {"Play", 4, dsb_play, 0},
    {"SetCurrentPosition", 2, dsb_set_current_position, 0},
    {"SetFormat", 2, dsb_set_format, 0},
    {"SetVolume", 2, dsb_set_volume, 0},
    {"SetPan", 2, dsb_set_pan, 0},
    {"SetFrequency", 2, dsb_set_frequency, 0},
    {"Stop", 1, dsb_stop, 0},
    {"Unlock", 5, NULL, S_OK},
    {"Restore", 1, NULL, S_OK},
    {"SetFX", 4, NULL, E_NOTIMPL},
    {"AcquireResources", 4, NULL, S_OK},
    {"GetObjectInPath", 5, NULL, E_NOTIMPL},
};
static COM_IFACE(IDirectSoundBuffer8, dsb_methods);

// The getters of the 3D interfaces are not expected (fatal until seen).
static const struct com_method ds3dl_methods[] = {
    COM_UNKNOWN,
    {"GetAllParameters", 2, NULL, COM_FATAL},
    {"GetDistanceFactor", 2, NULL, COM_FATAL},
    {"GetDopplerFactor", 2, NULL, COM_FATAL},
    {"GetOrientation", 3, NULL, COM_FATAL},
    {"GetPosition", 2, NULL, COM_FATAL},
    {"GetRolloffFactor", 2, NULL, COM_FATAL},
    {"GetVelocity", 2, NULL, COM_FATAL},
    {"SetAllParameters", 3, NULL, S_OK},
    {"SetDistanceFactor", 3, NULL, S_OK},
    {"SetDopplerFactor", 3, NULL, S_OK},
    {"SetOrientation", 8, NULL, S_OK},
    {"SetPosition", 5, NULL, S_OK},
    {"SetRolloffFactor", 3, NULL, S_OK},
    {"SetVelocity", 5, NULL, S_OK},
    {"CommitDeferredSettings", 1, NULL, S_OK},
};
static COM_IFACE(IDirectSound3DListener, ds3dl_methods);

static const struct com_method ds3db_methods[] = {
    COM_UNKNOWN,
    {"GetAllParameters", 2, NULL, COM_FATAL},
    {"GetConeAngles", 3, NULL, COM_FATAL},
    {"GetConeOrientation", 2, NULL, COM_FATAL},
    {"GetConeOutsideVolume", 2, NULL, COM_FATAL},
    {"GetMaxDistance", 2, NULL, COM_FATAL},
    {"GetMinDistance", 2, NULL, COM_FATAL},
    {"GetMode", 2, NULL, COM_FATAL},
    {"GetPosition", 2, NULL, COM_FATAL},
    {"GetVelocity", 2, NULL, COM_FATAL},
    {"SetAllParameters", 3, NULL, S_OK},
    {"SetConeAngles", 4, NULL, S_OK},
    {"SetConeOrientation", 5, NULL, S_OK},
    {"SetConeOutsideVolume", 3, NULL, S_OK},
    {"SetMaxDistance", 3, NULL, S_OK},
    {"SetMinDistance", 3, NULL, S_OK},
    {"SetMode", 3, NULL, S_OK},
    {"SetPosition", 5, NULL, S_OK},
    {"SetVelocity", 5, NULL, S_OK},
};
static COM_IFACE(IDirectSound3DBuffer, ds3db_methods);

// QuerySupport(this, guid, id, out support): no property sets (no EAX)
static void ks_query_support(struct guest_regs *r) {
    if (ARG(3)) gwrite32(ARG(3), 0);
    RET(0x80070490u); // E_PROP_ID_UNSUPPORTED
}
static const struct com_method ks_methods[] = {
    COM_UNKNOWN,
    {"Get", 8, NULL, 0x80070490u},
    {"Set", 7, NULL, 0x80070490u},
    {"QuerySupport", 4, ks_query_support, 0},
};
static COM_IFACE(IKsPropertySet, ks_methods);

// CreateSoundBuffer(this, DSBUFFERDESC*, out, outer)
static void ds_create_sound_buffer(struct guest_regs *r) {
    gaddr_t d = ARG(1);
    struct ds_buffer *b = calloc(1, sizeof *b);
    b->flags = gread32(d + 4);
    gaddr_t wfx = gread32(d + 16);
    if (b->flags & DSBCAPS_PRIMARYBUFFER) {
        static const uint8_t def[16] = {1, 0, 2, 0, 0x44, 0xac, 0, 0, 0x10, 0xb1, 2, 0, 4, 0, 16, 0}; // 44.1 kHz stereo 16 bit
        memcpy(b->fmt, def, 16);
        b->freq = 44100, b->channels = 2, b->bits = 16, b->align = 4;
    } else {
        b->bytes = gread32(d + 8);
        if (!wfx || !b->bytes) {
            free(b);
            gwrite32(ARG(2), 0);
            RET(DSERR_INVALIDPARAM);
        }
        set_format(b, wfx);
        b->data = gheap_calloc(1, b->bytes);
    }
    static int logged;
    if (logged++ < 8)
        LOGI("dsound: CreateSoundBuffer flags %#x, %u bytes, %u Hz, %u channels", b->flags, b->bytes, b->freq, b->fmt[2]);
    gwrite32(ARG(2), add_buffer(b));
    RET(S_OK);
}
// GetCaps(this, DSCAPS*)
static void ds_get_caps(struct guest_regs *r) {
    gaddr_t c = ARG(1);
    uint32_t size = gread32(c);
    if (size > 96) size = 96;
    memset(g2h(c + 4), 0, size - 4);
    gwrite32(c + 4, 0xf3f);     // primary/secondary mono, stereo, 8 and 16 bit, continuous rate, emulated driver
    gwrite32(c + 8, 100);       // secondary sample rates
    gwrite32(c + 12, 200000);
    gwrite32(c + 16, 1);        // primary buffers
    RET(S_OK);
}
// DuplicateSoundBuffer(this, original, out): a copy of the data
static void ds_duplicate_sound_buffer(struct guest_regs *r) {
    struct ds_buffer *o = com_state(ARG(1));
    struct ds_buffer *b = malloc(sizeof *b);
    pthread_mutex_lock(&mix_lock);
    *b = *o;
    pthread_mutex_unlock(&mix_lock);
    b->playing = false;
    b->pos = 0;
    if (o->data) b->data = gheap_memdup(g2h(o->data), o->bytes);
    gwrite32(ARG(2), add_buffer(b));
    RET(S_OK);
}
static void ds_get_speaker_config(struct guest_regs *r) {
    gwrite32(ARG(1), 4); // DSSPEAKER_STEREO
    RET(S_OK);
}

static const struct com_method ds_methods[] = {
    COM_UNKNOWN,
    {"CreateSoundBuffer", 4, ds_create_sound_buffer, 0},
    {"GetCaps", 2, ds_get_caps, 0},
    {"DuplicateSoundBuffer", 3, ds_duplicate_sound_buffer, 0},
    {"SetCooperativeLevel", 3, NULL, S_OK},
    {"Compact", 1, NULL, S_OK},
    {"GetSpeakerConfig", 2, ds_get_speaker_config, 0},
    {"SetSpeakerConfig", 2, NULL, S_OK},
    {"Initialize", 2, NULL, S_OK},
    {"VerifyCertification", 2, NULL, E_NOTIMPL},
};
static COM_IFACE(IDirectSound8, ds_methods);

// DirectSoundCreate8(guid, out, outer)
WAPI(dsound, DirectSoundCreate8, 3) {
    LOGI("dsound: DirectSoundCreate8");
    gwrite32(ARG(1), com_new(&IDirectSound8, NULL));
    RET(S_OK);
}
THUNK_AS(w_dsound_ord11, "dsound.dll!#11") {
    r->pop = 12;
    wimpl_dsound_DirectSoundCreate8(r);
}
THUNK_AS(w_dsound_ord1, "dsound.dll!#1") { // DirectSoundCreate
    r->pop = 12;
    wimpl_dsound_DirectSoundCreate8(r);
}
