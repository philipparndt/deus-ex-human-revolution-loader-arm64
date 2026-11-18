// winmm: waveOut on CoreAudio (AudioQueue), the rest (mixer, aux, joystick,
// MCI, waveIn) reports no devices.
//
// waveOut: every waveOutWrite enqueues a copy of the block; when the queue is
// done with it, the guest's WAVEHDR gets WHDR_DONE and the callback (event or
// window message) fires. Function callbacks run on a host thread attached to
// the guest (see win_call_on_host_thread).
#include "win.h"

#include <AudioToolbox/AudioToolbox.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

enum { WHDR_DONE = 1, WHDR_PREPARED = 2, WHDR_INQUEUE = 0x10 };
enum { CALLBACK_TYPEMASK = 0x70000, CALLBACK_NULL = 0, CALLBACK_WINDOW = 0x10000, CALLBACK_THREAD = 0x20000,
       CALLBACK_FUNCTION = 0x30000, CALLBACK_EVENT = 0x50000 };
enum { WOM_OPEN = 0x3bb, WOM_CLOSE = 0x3bc, WOM_DONE = 0x3bd };
enum { MMSYSERR_NOERROR = 0, MMSYSERR_BADDEVICEID = 2, MMSYSERR_INVALHANDLE = 5, MMSYSERR_NODRIVER = 6,
       WAVERR_BADFORMAT = 32 };

struct waveout {
    AudioQueueRef q;
    uint32_t handle;
    uint32_t cb_type, cb, instance;
    uint32_t block_align, rate;
    uint64_t bytes_done; // completed blocks
    int queued;
    pthread_mutex_t m;
    bool started;
};

#define MAX_WO 8
static struct waveout *wos[MAX_WO];

static struct waveout *wo_get(uint32_t h) {
    uint32_t i = h - 0xa0000;
    return h >= 0xa0000 && i < MAX_WO ? wos[i] : NULL;
}

extern uint32_t win_send_message(uint32_t hwnd, uint32_t m, uint32_t wp, uint32_t lp);
void win_post_message(uint32_t hwnd, uint32_t m, uint32_t wp, uint32_t lp);
void win_signal_event(uint32_t h);
void win_post_thread_message(uint32_t tid, uint32_t m, uint32_t wp, uint32_t lp);
void win_call_guest_async(gaddr_t fn, int n, const uint32_t *args);

static void notify(struct waveout *w, uint32_t msg, uint32_t p1) {
    switch (w->cb_type) {
    case CALLBACK_EVENT: win_signal_event(w->cb); break;
    case CALLBACK_WINDOW: win_post_message(w->cb, msg, w->handle, p1); break;
    case CALLBACK_THREAD: win_post_thread_message(w->cb, msg, w->handle, p1); break;
    case CALLBACK_FUNCTION: {
        uint32_t a[5] = {w->handle, msg, w->instance, p1, 0};
        win_call_guest_async(w->cb, 5, a);
        break;
    }
    default: break;
    }
}

static void done_cb(void *user, AudioQueueRef q, AudioQueueBufferRef b) {
    struct waveout *w = user;
    gaddr_t hdr = (gaddr_t)(uintptr_t)b->mUserData;
    pthread_mutex_lock(&w->m);
    w->bytes_done += b->mAudioDataByteSize;
    w->queued--;
    pthread_mutex_unlock(&w->m);
    AudioQueueFreeBuffer(q, b);
    if (hdr) {
        uint32_t f = gread32(hdr + 16);
        gwrite32(hdr + 16, (f & ~(uint32_t)WHDR_INQUEUE) | WHDR_DONE);
        notify(w, WOM_DONE, hdr);
    }
}

// waveOutOpen(*hwo, device, WAVEFORMATEX*, callback, instance, flags)
WAPI(winmm, waveOutOpen, 6) {
    gaddr_t fmt = ARG(2);
    uint32_t flags = ARG(5);
    uint16_t tag = gread16(fmt), ch = gread16(fmt + 2), bits = gread16(fmt + 14);
    uint32_t rate = gread32(fmt + 4);
    if (tag != 1 || (bits != 8 && bits != 16) || ch < 1 || ch > 2) RET(WAVERR_BADFORMAT);
    if (flags & 1) RET(MMSYSERR_NOERROR); // WAVE_FORMAT_QUERY
    int slot = -1;
    for (int i = 0; i < MAX_WO && slot < 0; i++)
        if (!wos[i]) slot = i;
    if (slot < 0) RET(MMSYSERR_NODRIVER);
    struct waveout *w = calloc(1, sizeof *w);
    pthread_mutex_init(&w->m, NULL);
    w->handle = 0xa0000 + (uint32_t)slot;
    w->cb_type = flags & CALLBACK_TYPEMASK;
    w->cb = ARG(3);
    w->instance = ARG(4);
    w->block_align = ch * bits / 8u;
    w->rate = rate;
    AudioStreamBasicDescription d = {0};
    d.mSampleRate = rate;
    d.mFormatID = kAudioFormatLinearPCM;
    d.mFormatFlags = bits == 16 ? kLinearPCMFormatFlagIsSignedInteger | kLinearPCMFormatFlagIsPacked : kLinearPCMFormatFlagIsPacked;
    d.mBytesPerPacket = d.mBytesPerFrame = w->block_align;
    d.mFramesPerPacket = 1;
    d.mChannelsPerFrame = ch;
    d.mBitsPerChannel = bits;
    OSStatus st = AudioQueueNewOutput(&d, done_cb, w, NULL, kCFRunLoopCommonModes, 0, &w->q);
    if (st) {
        LOGE("winmm: AudioQueueNewOutput failed (%d)", (int)st);
        free(w);
        RET(MMSYSERR_NODRIVER);
    }
    wos[slot] = w;
    if (ARG(0)) gwrite32(ARG(0), w->handle);
    LOGI("winmm: waveOut %u Hz, %u bit, %u channels, callback type %#x", rate, bits, ch, w->cb_type);
    notify(w, WOM_OPEN, 0);
    RET(MMSYSERR_NOERROR);
}

WAPI(winmm, waveOutPrepareHeader, 3) {
    gwrite32(ARG(1) + 16, (gread32(ARG(1) + 16) & ~(uint32_t)WHDR_DONE) | WHDR_PREPARED);
    RET(0);
}
WAPI(winmm, waveOutUnprepareHeader, 3) {
    gwrite32(ARG(1) + 16, gread32(ARG(1) + 16) & ~(uint32_t)WHDR_PREPARED);
    RET(0);
}

// WAVEHDR: lpData, dwBufferLength, dwBytesRecorded, dwUser, dwFlags, dwLoops, lpNext, reserved
WAPI(winmm, waveOutWrite, 3) {
    struct waveout *w = wo_get(ARG(0));
    gaddr_t hdr = ARG(1);
    if (!w) RET(MMSYSERR_INVALHANDLE);
    uint32_t len = gread32(hdr + 4);
    gwrite32(hdr + 16, (gread32(hdr + 16) & ~(uint32_t)WHDR_DONE) | WHDR_INQUEUE);
    AudioQueueBufferRef b;
    if (AudioQueueAllocateBuffer(w->q, len ? len : w->block_align, &b)) RET(MMSYSERR_NODRIVER);
    memcpy(b->mAudioData, g2h(gread32(hdr)), len);
    b->mAudioDataByteSize = len;
    b->mUserData = (void *)(uintptr_t)hdr;
    pthread_mutex_lock(&w->m);
    w->queued++;
    pthread_mutex_unlock(&w->m);
    AudioQueueEnqueueBuffer(w->q, b, 0, NULL);
    if (!w->started) {
        w->started = true;
        AudioQueueStart(w->q, NULL);
    }
    RET(0);
}

WAPI(winmm, waveOutReset, 1) {
    struct waveout *w = wo_get(ARG(0));
    if (!w) RET(MMSYSERR_INVALHANDLE);
    AudioQueueReset(w->q); // returns all buffers through done_cb
    RET(0);
}
WAPI(winmm, waveOutPause, 1) {
    struct waveout *w = wo_get(ARG(0));
    if (w) AudioQueuePause(w->q);
    RET(0);
}
WAPI(winmm, waveOutRestart, 1) {
    struct waveout *w = wo_get(ARG(0));
    if (w) AudioQueueStart(w->q, NULL);
    RET(0);
}
WAPI(winmm, waveOutClose, 1) {
    struct waveout *w = wo_get(ARG(0));
    if (!w) RET(MMSYSERR_INVALHANDLE);
    AudioQueueStop(w->q, true);
    AudioQueueDispose(w->q, true);
    wos[ARG(0) - 0xa0000] = NULL;
    notify(w, WOM_CLOSE, 0);
    free(w);
    RET(0);
}

// waveOutGetPosition(h, MMTIME*, size): wType, then the value
WAPI(winmm, waveOutGetPosition, 3) {
    struct waveout *w = wo_get(ARG(0));
    if (!w) RET(MMSYSERR_INVALHANDLE);
    uint64_t bytes = 0;
    AudioTimeStamp ts;
    if (w->started && AudioQueueGetCurrentTime(w->q, NULL, &ts, NULL) == 0 && (ts.mFlags & kAudioTimeStampSampleTimeValid))
        bytes = (uint64_t)ts.mSampleTime * w->block_align;
    else {
        pthread_mutex_lock(&w->m);
        bytes = w->bytes_done;
        pthread_mutex_unlock(&w->m);
    }
    gaddr_t mt = ARG(1);
    uint32_t type = gread32(mt);
    if (type == 2) gwrite32(mt + 4, (uint32_t)(bytes / w->block_align)); // TIME_SAMPLES
    else {
        gwrite32(mt, 4); // TIME_BYTES
        gwrite32(mt + 4, (uint32_t)bytes);
    }
    RET(0);
}

WAPI(winmm, waveOutGetNumDevs, 0) { RET(1); }
// WAVEOUTCAPSA: wMid, wPid, vDriverVersion, szPname[32], dwFormats, wChannels, wReserved1, dwSupport
static uint32_t wo_caps(gaddr_t p, uint32_t size, bool wide) {
    memset(g2h(p), 0, size);
    gwrite16(p, 1);
    gwrite16(p + 2, 1);
    gwrite32(p + 4, 0x500);
    uint32_t o = 8;
    if (wide) win_put_wstr(p + o, 32, "Mac Audio"), o += 64;
    else win_put_astr(p + o, 32, "Mac Audio"), o += 32;
    gwrite32(p + o, 0xfff);     // all 11/22/44 kHz formats
    gwrite16(p + o + 4, 2);
    gwrite32(p + o + 8, 0x2c);  // WAVECAPS_VOLUME | LRVOLUME | SAMPLEACCURATE
    return 0;
}
WAPI(winmm, waveOutGetDevCapsA, 3) { RET(wo_caps(ARG(1), ARG(2), false)); }
WAPI(winmm, waveOutGetDevCapsW, 3) { RET(wo_caps(ARG(1), ARG(2), true)); }
WAPI(winmm, waveOutSetVolume, 2) { RET(0); }
WAPI(winmm, waveOutGetVolume, 2) {
    if (ARG(1)) gwrite32(ARG(1), 0xffffffff);
    RET(0);
}

// --- no input, mixer, aux, joystick, CD audio --------------------------------------------------------------------------
WAPI(winmm, waveInGetNumDevs, 0) { RET(0); }
WAPI(winmm, waveInOpen, 6) { RET(MMSYSERR_NODRIVER); }
WAPI(winmm, waveInClose, 1) { RET(MMSYSERR_INVALHANDLE); }
WAPI(winmm, waveInStart, 1) { RET(MMSYSERR_INVALHANDLE); }
WAPI(winmm, waveInStop, 1) { RET(MMSYSERR_INVALHANDLE); }
WAPI(winmm, waveInReset, 1) { RET(MMSYSERR_INVALHANDLE); }
WAPI(winmm, waveInAddBuffer, 3) { RET(MMSYSERR_INVALHANDLE); }
WAPI(winmm, waveInPrepareHeader, 3) { RET(MMSYSERR_INVALHANDLE); }
WAPI(winmm, waveInUnprepareHeader, 3) { RET(MMSYSERR_INVALHANDLE); }
WAPI(winmm, mixerGetNumDevs, 0) { RET(0); }
WAPI(winmm, mixerGetDevCapsA, 3) { RET(MMSYSERR_BADDEVICEID); }
WAPI(winmm, mixerGetLineInfoA, 3) { RET(MMSYSERR_BADDEVICEID); }
WAPI(winmm, mixerGetControlDetailsA, 3) { RET(MMSYSERR_BADDEVICEID); }
WAPI(winmm, mixerSetControlDetails, 3) { RET(MMSYSERR_BADDEVICEID); }
WAPI(winmm, mixerOpen, 5) { RET(MMSYSERR_BADDEVICEID); }
WAPI(winmm, auxGetNumDevs, 0) { RET(0); }
WAPI(winmm, auxGetDevCapsA, 3) { RET(MMSYSERR_BADDEVICEID); }
WAPI(winmm, auxSetVolume, 2) { RET(MMSYSERR_BADDEVICEID); }
WAPI(winmm, joyGetNumDevs, 0) { RET(0); }
WAPI(winmm, joyGetDevCapsA, 3) { RET(167); } // JOYERR_UNPLUGGED
WAPI(winmm, joyGetDevCapsW, 3) { RET(167); }
WAPI(winmm, joyGetPosEx, 2) { RET(167); }
WAPI(winmm, joyGetPos, 2) { RET(167); }
WAPI(winmm, mciSendCommandA, 4) { RET(0x113); } // MCIERR_DEVICE_NOT_INSTALLED-ish: no CD audio
WAPI(winmm, mciSendCommandW, 4) { RET(0x113); }
WAPI(winmm, mciSendStringA, 4) { RET(0x113); }
WAPI(winmm, mciGetErrorStringA, 3) {
    win_put_astr(ARG(1), ARG(2), "No CD audio");
    RET(1);
}

// timeSetEvent(delay, resolution, proc, user, flags): periodic or one-shot timer
// calling the guest from a host thread
struct mmtimer {
    uint32_t id, delay, proc, user, flags;
    volatile bool active;
};
static struct mmtimer mmt[16];
static void *mmtimer_thread(void *arg) {
    struct mmtimer *t = arg;
    do {
        usleep(t->delay * 1000);
        if (!t->active) break;
        if (t->flags & 0x10) win_signal_event(t->proc); // TIME_CALLBACK_EVENT_SET
        else {
            uint32_t a[5] = {t->id, 0, t->user, 0, 0};
            win_call_guest_async(t->proc, 5, a);
        }
    } while ((t->flags & 1) && t->active); // TIME_PERIODIC
    t->active = false;
    return NULL;
}
WAPI(winmm, timeSetEvent, 5) {
    for (int i = 0; i < 16; i++)
        if (!mmt[i].active) {
            mmt[i] = (struct mmtimer){(uint32_t)i + 1, ARG(0) ? ARG(0) : 1, ARG(2), ARG(3), ARG(4), true};
            pthread_t t;
            pthread_create(&t, NULL, mmtimer_thread, &mmt[i]);
            pthread_detach(t);
            RET(mmt[i].id);
        }
    RET(0);
}
WAPI(winmm, timeKillEvent, 1) {
    if (ARG(0) >= 1 && ARG(0) <= 16) mmt[ARG(0) - 1].active = false;
    RET(0);
}
