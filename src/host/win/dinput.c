// DirectInput 8: the system mouse (movement and buttons from user32.m); the keyboard
// device exists but reports no keys (games seen so far take keys from window messages).
#include "com.h"

#include "../gmem.h"

#include <stdlib.h>
#include <string.h>

#define DIERR_DEVICENOTREG 0x80040154u

struct di_device {
    bool mouse;
    uint32_t state_size;
};

// GetCapabilities(this, DIDEVCAPS*)
static void did_get_capabilities(struct guest_regs *r) {
    struct di_device *d = com_state(ARG(0));
    gaddr_t c = ARG(1);
    gwrite32(c + 4, 1 | 2);                    // DIDC_ATTACHED | DIDC_POLLEDDEVICE off: attached, emulated
    gwrite32(c + 8, d->mouse ? 0x12 : 0x413);  // DI8DEVTYPE_MOUSE / KEYBOARD (PC enhanced)
    gwrite32(c + 12, d->mouse ? 3 : 0);        // axes
    gwrite32(c + 16, d->mouse ? 3 : 256);      // buttons
    gwrite32(c + 20, 0);
    RET(S_OK);
}
struct win_di_event {
    uint32_t ofs, data, time, seq;
};
void win_di_mouse_acquire(bool on);
void win_di_mouse_state(int32_t *dx, int32_t *dy, int32_t *dz, uint8_t buttons[8]);
int win_di_mouse_events(struct win_di_event *out, int max, bool peek);

// GetDeviceState(this, size, data): DIMOUSESTATE(2) = lX, lY, lZ, 4 (8) buttons; movement since the last call
static void did_get_device_state(struct guest_regs *r) {
    struct di_device *d = com_state(ARG(0));
    if (!ARG(2) || !ARG(1)) RET(S_OK);
    memset(g2h(ARG(2)), 0, ARG(1));
    if (d->mouse && ARG(1) >= 16) {
        int32_t v[3];
        uint8_t b[8];
        win_di_mouse_state(&v[0], &v[1], &v[2], b);
        memcpy(g2h(ARG(2)), v, 12);
        memcpy((uint8_t *)g2h(ARG(2)) + 12, b, ARG(1) >= 20 ? 8 : 4);
    }
    RET(S_OK);
}
// GetDeviceData(this, object size, DIDEVICEOBJECTDATA*, inout count, flags: 1 peek): buffered events
// {dwOfs, dwData, dwTimeStamp, dwSequence[, uAppData]}
static void did_get_device_data(struct guest_regs *r) {
    struct di_device *d = com_state(ARG(0));
    if (!ARG(3)) RET(S_OK);
    uint32_t max = gread32(ARG(3)), size = ARG(1), n = 0;
    if (d->mouse && size >= 16) {
        struct win_di_event ev[512];
        if (max > 512) max = 512;
        n = (uint32_t)win_di_mouse_events(ARG(2) ? ev : NULL, (int)max, (ARG(4) & 1) != 0);
        for (uint32_t i = 0; ARG(2) && i < n; i++) {
            gaddr_t p = ARG(2) + i * size;
            memset(g2h(p), 0, size);
            gwrite32(p, ev[i].ofs), gwrite32(p + 4, ev[i].data), gwrite32(p + 8, ev[i].time), gwrite32(p + 12, ev[i].seq);
        }
    }
    gwrite32(ARG(3), n);
    RET(S_OK);
}
static void did_acquire(struct guest_regs *r) {
    struct di_device *d = com_state(ARG(0));
    if (d->mouse) win_di_mouse_acquire(true);
    RET(S_OK);
}
static void did_unacquire(struct guest_regs *r) {
    struct di_device *d = com_state(ARG(0));
    if (d->mouse) win_di_mouse_acquire(false);
    RET(S_OK);
}

static const struct com_method did_methods[] = {
    COM_UNKNOWN,
    {"GetCapabilities", 2, did_get_capabilities, 0},
    {"EnumObjects", 4, NULL, S_OK},
    {"GetProperty", 3, NULL, E_NOTIMPL},
    {"SetProperty", 3, NULL, S_OK},
    {"Acquire", 1, did_acquire, 0},
    {"Unacquire", 1, did_unacquire, 0},
    {"GetDeviceState", 3, did_get_device_state, 0},
    {"GetDeviceData", 5, did_get_device_data, 0},
    {"SetDataFormat", 2, NULL, S_OK},
    {"SetEventNotification", 2, NULL, S_OK},
    {"SetCooperativeLevel", 3, NULL, S_OK},
    {"GetObjectInfo", 4, NULL, E_NOTIMPL},
    {"GetDeviceInfo", 2, NULL, E_NOTIMPL},
    {"RunControlPanel", 3, NULL, S_OK},
    {"Initialize", 4, NULL, S_OK},
    {"CreateEffect", 5, NULL, E_NOTIMPL},
    {"EnumEffects", 4, NULL, S_OK},
    {"GetEffectInfo", 3, NULL, E_NOTIMPL},
    {"GetForceFeedbackState", 2, NULL, E_NOTIMPL},
    {"SendForceFeedbackCommand", 2, NULL, E_NOTIMPL},
    {"EnumCreatedEffectObjects", 4, NULL, S_OK},
    {"Escape", 2, NULL, E_NOTIMPL},
    {"Poll", 1, NULL, S_OK},
    {"SendDeviceData", 5, NULL, E_NOTIMPL},
    {"EnumEffectsInFile", 5, NULL, S_OK},
    {"WriteEffectToFile", 5, NULL, E_NOTIMPL},
    {"BuildActionMap", 4, NULL, E_NOTIMPL},
    {"SetActionMap", 4, NULL, E_NOTIMPL},
    {"GetImageInfo", 2, NULL, E_NOTIMPL},
};
static COM_IFACE(IDirectInputDevice8, did_methods);

// GUID_SysMouse 6F1D2B60-D5A0-11CF-BFC7-444553540000, GUID_SysKeyboard 6F1D2B61-...
// CreateDevice(this, rguid, out, outer)
static void di_create_device(struct guest_regs *r) {
    uint32_t d1 = gread32(ARG(1));
    LOGI("dinput: CreateDevice {%08x-...}", d1);
    if (d1 != 0x6f1d2b60 && d1 != 0x6f1d2b61) {
        gwrite32(ARG(2), 0);
        RET(DIERR_DEVICENOTREG);
    }
    struct di_device *d = calloc(1, sizeof *d);
    d->mouse = d1 == 0x6f1d2b60;
    gwrite32(ARG(2), com_new(&IDirectInputDevice8, d));
    RET(S_OK);
}

static const struct com_method di_methods[] = {
    COM_UNKNOWN,
    {"CreateDevice", 4, di_create_device, 0},
    {"EnumDevices", 5, NULL, S_OK}, // no callbacks: no game controllers
    {"GetDeviceStatus", 2, NULL, S_OK},
    {"RunControlPanel", 3, NULL, S_OK},
    {"Initialize", 3, NULL, S_OK},
    {"FindDevice", 4, NULL, DIERR_DEVICENOTREG},
    {"EnumDevicesBySemantics", 6, NULL, S_OK},
    {"ConfigureDevices", 5, NULL, E_NOTIMPL},
};
static COM_IFACE(IDirectInput8, di_methods);

// DirectInput8Create(hinst, version, riid, out, outer)
WAPI(dinput8, DirectInput8Create, 5) {
    LOGI("dinput: DirectInput8Create(version %#x)", ARG(1));
    gwrite32(ARG(3), com_new(&IDirectInput8, NULL));
    RET(S_OK);
}
