#include <atomic>

#include <Arduino.h>
#include <NimBLEDevice.h>
#include <NimBLEHIDDevice.h>
#include <NimBLELog.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>

#include "local_config.h"
static const char* TARGET = OPENSIRI_REMOTE_ADDRESS;

NimBLEClient* client = nullptr;
NimBLEServer* server = nullptr;
NimBLEHIDDevice* hid = nullptr;

NimBLECharacteristic* mouseReport = nullptr;
NimBLECharacteristic* keyboardReport = nullptr;
NimBLECharacteristic* mediaReport = nullptr;

// Adjustable parameters
static constexpr float MOUSE_GAIN = 0.45f;
static constexpr float SCROLL_STEP = 70.0f;

struct RemotePacket {
    uint8_t len;
    uint8_t data[20];
};

static QueueHandle_t inputQueue;

static uint8_t previousButtons = 0;
static uint8_t previousCount = 0;
static uint8_t previousContacts = 0;

static float previousX = 0;
static float previousY = 0;
static float remainderX = 0;
static float remainderY = 0;
static float remainderWheel = 0;

// HID Report IDs:
// 1: Mouse (buttons, X, Y, wheel)
// 2: Keyboard (8 bytes)
// 3: Consumer control (3 bits)

static uint8_t reportMap[] = {
    // Mouse
    0x05,0x01, 0x09,0x02, 0xA1,0x01,
    0x85,0x01,
    0x09,0x01, 0xA1,0x00,
    0x05,0x09, 0x19,0x01, 0x29,0x03,
    0x15,0x00, 0x25,0x01,
    0x95,0x03, 0x75,0x01, 0x81,0x02,
    0x95,0x01, 0x75,0x05, 0x81,0x03,
    0x05,0x01,
    0x09,0x30, 0x09,0x31, 0x09,0x38,
    0x15,0x81, 0x25,0x7F,
    0x75,0x08, 0x95,0x03, 0x81,0x06,
    0x05,0x0C, 0x0A,0x38,0x02,
    0x15,0x81, 0x25,0x7F,
    0x75,0x08, 0x95,0x01, 0x81,0x06,
    0xC0,0xC0,

    // Keyboard
    0x05,0x01, 0x09,0x06, 0xA1,0x01,
    0x85,0x02,
    0x05,0x07, 0x19,0xE0, 0x29,0xE7,
    0x15,0x00, 0x25,0x01,
    0x75,0x01, 0x95,0x08, 0x81,0x02,
    0x75,0x08, 0x95,0x01, 0x81,0x03,
    0x19,0x00, 0x29,0x65,
    0x15,0x00, 0x25,0x65,
    0x75,0x08, 0x95,0x06, 0x81,0x00,
    0xC0,


    // Media and system controls
    0x05,0x0C, 0x09,0x01, 0xA1,0x01,
    0x85,0x03,
    0x15,0x00, 0x25,0x01,
    0x75,0x01, 0x95,0x07,
    0x09,0xE9, // Bit 0: Volume Up
    0x09,0xEA, // Bit 1: Volume Down
    0x09,0xCD, // Bit 2: Play/Pause
    0x09,0xCF, // Bit 3: Siri
    0x09,0x40, // Bit 4: Home
    0x0A,0x21,0x02, // Bit 5: Spotlight
    0x0A,0x9D,0x02, // Bit 6: Globe
    0x81,0x02,
    0x75,0x01, 0x95,0x01, 0x81,0x03,
    0xC0
};

bool hostConnected() {
    return server && server->getConnectedCount() > 0;
}


void sendMousePan(uint8_t buttons, int x, int y,
                  int wheel, int pan) {
    if (!hostConnected()) return;

    uint8_t data[5] = {
        buttons,
        (uint8_t)(int8_t)constrain(x,-127,127),
        (uint8_t)(int8_t)constrain(y,-127,127),
        (uint8_t)(int8_t)constrain(wheel,-127,127),
        (uint8_t)(int8_t)constrain(pan,-127,127)
    };

    mouseReport->setValue(data, sizeof(data));
    mouseReport->notify();
}

void sendMouse(uint8_t buttons, int x, int y, int wheel) {
    sendMousePan(buttons,x,y,wheel,0);
}

void sendKeyboard(uint8_t usage) {
    if (!hostConnected()) return;

    uint8_t data[8] = {};
    data[2] = usage;

    keyboardReport->setValue(data, sizeof(data));
    keyboardReport->notify();
}

void tapKey(uint8_t usage) {
    if (!hostConnected()) return;

    sendKeyboard(usage);
    delay(25);
    sendKeyboard(0);

    NIMBLE_LOGI("BRIDGE","KEY=%02X",usage);
}


static uint8_t systemMedia = 0;

void sendMedia(uint8_t buttons) {
    if (!hostConnected()) return;

    uint8_t data = systemMedia;

    if (buttons & 0x02) data |= 0x01;
    if (buttons & 0x04) data |= 0x02;
    if (buttons & 0x08) data |= 0x04;
    // Siri now uses Home long press.

    mediaReport->setValue(&data,1);
    mediaReport->notify();
}



static bool dpadMode = false;
static bool dpadTouch = false;
static bool dpadConsumed = false;

static int dpadStartX = 0;
static int dpadStartY = 0;
static int dpadLastX = 0;
static int dpadLastY = 0;

static uint32_t dpadStartTime = 0;

// Initial calibration values.
static constexpr int PAD_CENTER_X = -1000;
static constexpr int PAD_CENTER_Y = -231;
static constexpr int PAD_EDGE = 480;
static constexpr int DPAD_STEP = 300;
static constexpr int TAP_SLOP = 180;
static constexpr uint8_t KEY_SELECT = 0x28;

void resetDpad() {
    dpadTouch = false;
    dpadConsumed = false;
}

uint8_t directionKey(int dx, int dy) {
    if (abs(dx) >= abs(dy))
        return dx > 0 ? 0x4F : 0x50;

    return dy > 0 ? 0x52 : 0x51;
}

uint8_t edgeKey(int x, int y) {
    int dx = x - PAD_CENTER_X;
    int dy = y - PAD_CENTER_Y;

    if (max(abs(dx),abs(dy)) < PAD_EDGE)
        return 0;

    return directionKey(dx,dy);
}


#define TRACKPAD_V04 1

static constexpr float SCROLL_V4 = 55.0f;
static constexpr int EDGE_X = -198;
static constexpr int EDGE_THRESHOLD = 60;
static bool edgePending = false;
static bool edgeScroll = false;
static constexpr int TAP_DISTANCE = 100;
static constexpr uint32_t TAP_TIME = 230;
static constexpr uint32_t MULTICLICK_MS = 400;


#define BUTTONS_V043 1

static constexpr uint32_t TV_HOLD_MS = 750;

// Index 0: Menu; index 1: TV.
static uint8_t clickCount[2] = {};
static bool keyDown[2] = {};
static bool holdFired[2] = {};
static uint32_t pressedAt[2] = {};
static uint32_t releasedAt[2] = {};


#define HOME_V044 1

static uint8_t homePhase = 0;
static uint32_t homeDeadline = 0;

void resetClicks() {
    homePhase = 0;
    systemMedia &= ~0x10;

    for (int i=0; i<2; ++i) {
        clickCount[i] = 0;
        keyDown[i] = false;
        holdFired[i] = false;
        pressedAt[i] = releasedAt[i] = 0;
    }
}

static bool touching = false;
static bool scrollMode = false;
static bool physicalClick = false;
static uint8_t maxFingers = 0;
static uint8_t lastFingers = 0;
static uint8_t lastContacts = 0;

static int scrollAxis = 0;
static float tx = 0, ty = 0;
static float travel = 0;
static float sx = 0, sy = 0;
static float vx = 0, vy = 0;
static float mx = 0, my = 0;

static uint32_t touchStart = 0;
static uint32_t lastFrame = 0;

static bool inertia = false;
static uint32_t inertiaStart = 0;
static uint32_t inertiaLast = 0;

void resetV4() {
    edgePending = false;
    edgeScroll = false;
    touching = false;
    scrollMode = false;
    physicalClick = false;
    maxFingers = lastFingers = lastContacts = 0;
    scrollAxis = 0;
    travel = sx = sy = vx = vy = mx = my = 0;
    inertia = false;
}


void keyboardState(uint8_t modifier, uint8_t key) {
    if (!hostConnected()) return;

    uint8_t data[8] = {};
    data[0] = modifier;
    data[2] = key;

    keyboardReport->setValue(data,8);

    bool ok = keyboardReport->notify();

    NIMBLE_LOGI("BRIDGE",
        "KEYBOARD mod=%02X key=%02X notify=%d",
        modifier,key,ok);
}

void shortcut(uint8_t modifier, uint8_t key) {
    if (!hostConnected()) return;

    keyboardState(modifier,key);
    delay(60);
    keyboardState(0,0);
}

void tapConsumer(uint8_t mask) {
    if (!hostConnected()) return;

    systemMedia |= mask;
    sendMedia(previousButtons);
    delay(80);

    systemMedia &= ~mask;
    sendMedia(previousButtons);
}


void setHome(bool down) {
    if (down)
        systemMedia |= 0x10;
    else
        systemMedia &= ~0x10;

    sendMedia(previousButtons);

    NIMBLE_LOGI("BRIDGE","HOME %s",
        down ? "DOWN" : "UP");
}

void cancelHomeAction() {
    if (!homePhase) return;

    homePhase = 0;
    setHome(false);
}

void startHomeAction(bool longPress) {
    if (!hostConnected()) return;

    cancelHomeAction();

    homePhase = longPress ? 4 : 1;
    homeDeadline = millis() +
        (longPress ? 1000 : 80);

    setHome(true);
}

void serviceHomeAction() {
    if (!homePhase) return;

    uint32_t now = millis();

    if ((int32_t)(now-homeDeadline) < 0)
        return;

    switch (homePhase) {
        case 1:
            setHome(false);
            homePhase = 2;
            homeDeadline = now+80;
            break;

        case 2:
            setHome(true);
            homePhase = 3;
            homeDeadline = now+80;
            break;

        case 3:
        case 4:
            setHome(false);
            homePhase = 0;
            break;
    }
}

void globeShortcut(uint8_t key) {
    if (!hostConnected()) return;

    // Globe down.
    systemMedia |= 0x40;
    sendMedia(previousButtons);
    delay(60);

    // Keyboard key down and up.
    keyboardState(0,key);
    delay(60);
    keyboardState(0,0);
    delay(35);

    // Globe up.
    systemMedia &= ~0x40;
    sendMedia(previousButtons);
}

void resetTracking();

void toggleMode() {
    sendMouse(0,0,0,0);
    keyboardState(0,0);

    dpadMode = !dpadMode;

    resetTracking();
    resetDpad();

    NIMBLE_LOGI("BRIDGE","MODE=%s",
        dpadMode ? "DPAD" : "MOUSE");
}

void fireClicks(int index) {
    uint8_t n = clickCount[index];
    clickCount[index] = 0;

    if (!n || !hostConnected()) return;

    if (index == 0) {
        // Menu.
        if (n == 1) {
            cancelHomeAction();
            tapConsumer(0x10);
            NIMBLE_LOGI("BRIDGE","MENU HOME");
        } else if (n == 2) {
            shortcut(0x08,0x2B);
            NIMBLE_LOGI("BRIDGE","MENU PREVIOUS APP");
        } else {
            tapConsumer(0x20);
            NIMBLE_LOGI("BRIDGE","MENU SPOTLIGHT");
        }
    } else {
        // TV.
        if (n == 1) {
            toggleMode();
        } else {
            startHomeAction(false);
            NIMBLE_LOGI("BRIDGE","TV APP SWITCHER");
        }
    }
}

void fireTvHold() {
    clickCount[1] = 0;
    holdFired[1] = true;

    globeShortcut(0x06); // Globe + C

    NIMBLE_LOGI("BRIDGE","TV CONTROL CENTER");
}

void updateClick(int index, bool down) {
    uint32_t now = millis();

    if (down) {
        if (keyDown[index]) return;

        if (clickCount[index] &&
            now-releasedAt[index] >= MULTICLICK_MS) {
            fireClicks(index);
        }

        keyDown[index] = true;
        holdFired[index] = false;
        pressedAt[index] = now;

    } else {
        if (!keyDown[index]) return;

        keyDown[index] = false;

        if (index == 1 &&
            !holdFired[index] &&
            now-pressedAt[index] >= TV_HOLD_MS) {
            fireTvHold();
        }

        if (holdFired[index]) {
            holdFired[index] = false;
            return;
        }

        clickCount[index]++;
        releasedAt[index] = now;

        NIMBLE_LOGI("BRIDGE","%s CLICKS=%u",
            index == 0 ? "MENU" : "TV",
            clickCount[index]);

        if ((index == 0 && clickCount[index] >= 3) ||
            (index == 1 && clickCount[index] >= 2)) {
            fireClicks(index);
        }
    }
}

void serviceButtons() {
    uint32_t now = millis();

    if (keyDown[1] &&
        !holdFired[1] &&
        now-pressedAt[1] >= TV_HOLD_MS) {
        fireTvHold();
    }

    for (int i=0; i<2; ++i) {
        if (!keyDown[i] &&
            clickCount[i] &&
            now-releasedAt[i] >= MULTICLICK_MS) {
            fireClicks(i);
        }
    }
}

void mouseTap(uint8_t button) {
    if (!hostConnected()) return;
    sendMouse(button,0,0,0);
    delay(20);
    sendMouse(0,0,0,0);
}

void emitScroll(uint8_t buttons) {
    int wheel = constrain((int)sy,-127,127);
    int pan = constrain((int)sx,-127,127);

    sy -= wheel;
    sx -= pan;

    if (wheel || pan)
        sendMousePan(buttons,0,0,wheel,pan);
}


void serviceV4() {
    uint32_t now = millis();

    if (!hostConnected()) {
        resetClicks();
        systemMedia = 0;
        inertia = false;
        return;
    }

    serviceHomeAction();
    serviceButtons();

    if (!inertia || dpadMode || touching)
        return;

    if (now-inertiaStart > 250 ||
        fabsf(vx)+fabsf(vy) < 0.08f) {
        inertia = false;
        sx = sy = 0;
        return;
    }

    if (now-inertiaLast >= 16) {
        inertiaLast = now;
        vx *= 0.75f;
        vy *= 0.75f;
        sx += vx;
        sy += vy;
        emitScroll(0);
    }
}

void resetTracking() {
    resetV4();
    previousCount = 0;
    previousContacts = 0;
    remainderX = 0;
    remainderY = 0;
    remainderWheel = 0;
}


void releaseAll() {
    resetClicks();
    systemMedia = 0;

    sendMouse(0,0,0,0);
    keyboardState(0,0);
    sendMedia(0);

    previousButtons = 0;
    resetTracking();
    resetDpad();
}


static int16_t signed12(uint16_t v) {
    v &= 0x0FFF;
    return (v & 0x0800) ? int(v)-4096 : int(v);
}

// BLE host callback: enqueue only.
void onInput(NimBLERemoteCharacteristic* chr,
             uint8_t* data, size_t len, bool notify) {

    if (len != 2 && len != 13 && len != 20) return;

    RemotePacket p = {};
    p.len = len;
    memcpy(p.data, data, len);

    xQueueSend(inputQueue, &p, 0);
}


void processDpad(const RemotePacket& p,
                 uint8_t buttons,
                 uint8_t changed) {

    const uint8_t* d = p.data;

    bool active = false;
    int x = 0;
    int y = 0;

    if (p.len >= 13 && d[0] == 1) {
        const uint8_t* b = d + 6;
        uint8_t state = b[6] & 7;

        if (state == 3 || state == 4) {
            x = signed12(
                b[0] | ((b[1] & 0x0F) << 8));

            y = signed12(
                (b[1] >> 4) | (b[2] << 4));

            active = true;
        }
    }

    if (active && !dpadTouch) {
        dpadTouch = true;
        dpadConsumed = (buttons & 0x80) != 0;

        dpadStartX = dpadLastX = x;
        dpadStartY = dpadLastY = y;
        dpadStartTime = millis();
    }

    // Physical click: edge direction or center Enter.
    if ((changed & 0x80) && (buttons & 0x80)) {
        uint8_t key = 0;

        if (active)
            key = edgeKey(x,y);
        else if (dpadTouch)
            key = edgeKey(dpadLastX,dpadLastY);

        tapKey(key ? key : KEY_SELECT);
        dpadConsumed = true;
        return;
    }

    // Swipe: emit one directional step per threshold.
    if (active && !(buttons & 0x80)) {
        int dx = x - dpadLastX;
        int dy = y - dpadLastY;

        if (max(abs(dx),abs(dy)) >= DPAD_STEP) {
            tapKey(directionKey(dx,dy));

            dpadLastX = x;
            dpadLastY = y;
            dpadConsumed = true;
        }
    }

    // Touch release: short edge tap.
    if (!active && p.len > 2 && dpadTouch) {
        if (d[0] != 2 &&
            !dpadConsumed &&
            millis() - dpadStartTime < 350 &&
            abs(dpadLastX-dpadStartX) < TAP_SLOP &&
            abs(dpadLastY-dpadStartY) < TAP_SLOP) {

            uint8_t key = edgeKey(
                dpadStartX,dpadStartY);

            if (key) tapKey(key);
        }

        resetDpad();
    }
}


void processTrackpad(const RemotePacket& p,
                     uint8_t buttons,
                     uint8_t changed) {

    const uint8_t* d = p.data;
    uint32_t now = millis();
    uint8_t left = (buttons & 0x80) ? 1 : 0;

    if (changed & 0x80) {
        inertia = false;
        physicalClick = true;
        sendMouse(left,0,0,0);
    }

    // A button-only packet is not a finger release.
    if (p.len <= 2) return;

    uint8_t n = 0;
    uint8_t contacts = 0;
    float x = 0, y = 0;

    uint8_t records = d[0];

    if ((records == 1 || records == 2) &&
        p.len >= 6 + 7 * records) {

        for (int i=0; i<records; i++) {
            const uint8_t* b = d+6+i*7;
            uint8_t state = b[6] & 7;

            if (state != 3 && state != 4)
                continue;

            x += signed12(
                b[0] | ((b[1]&15)<<8));

            y += signed12(
                (b[1]>>4) | (b[2]<<4));

            contacts |= 1 << ((b[6]>>3)&1);
            n++;
        }
    }

    // All fingers released.
    if (!n) {
        if (touching) {
            bool tap = !edgeScroll &&
                       !physicalClick &&
                       !left &&
                       travel < TAP_DISTANCE &&
                       now-touchStart < TAP_TIME;

            if (tap) {
                mouseTap(maxFingers == 2 ? 2 : 1);
                resetV4();
                return;
            }

            bool coast = scrollMode &&
                         !physicalClick &&
                         now-lastFrame < 90 &&
                         fabsf(vx)+fabsf(vy)>1.0f;

            touching = false;
            lastFingers = 0;
            inertia = coast;
            inertiaStart = inertiaLast = now;

            if (!coast) resetV4();
        }
        return;
    }

    x /= n;
    y /= n;

    // New gesture.
    if (!touching) {
        resetV4();

        touching = true;
        touchStart = lastFrame = now;

        scrollMode = n == 2;
        edgePending = n == 1 &&
                      x >= EDGE_X && !left;
        physicalClick = left != 0;

        maxFingers = lastFingers = n;
        lastContacts = contacts;
        tx = x;
        ty = y;
        return;
    }

    if (n > maxFingers) maxFingers = n;
    if (left) physicalClick = true;

    bool countChanged =
        n != lastFingers ||
        contacts != lastContacts;

    if (n == 2) {
        scrollMode = true;
        edgePending = false;
    }

    if (left || physicalClick) {
        edgePending = false;

        if (edgeScroll && maxFingers == 1) {
            edgeScroll = false;
            scrollMode = false;
        }
    }

    // Do not jump when the contact set changes.
    if (countChanged) {
        edgePending = false;
        if (n == 2) scrollAxis = 0;

        vx = vy = 0;
        tx = x;
        ty = y;
        lastFingers = n;
        lastContacts = contacts;
        lastFrame = now;
        return;
    }

    if (edgePending) {
        float ex = x-tx;
        float ey = y-ty;

        if (fabsf(ex)+fabsf(ey) < EDGE_THRESHOLD)
            return;

        edgePending = false;

        if (fabsf(ey) >= fabsf(ex)*1.5f) {
            scrollMode = true;
            edgeScroll = true;
            scrollAxis = 1;

            NIMBLE_LOGI("BRIDGE","EDGE SCROLL");
        } else {
            scrollMode = false;

            NIMBLE_LOGI("BRIDGE","EDGE MOUSE");
        }
    }

    float dx = x-tx;
    float dy = y-ty;
    uint32_t dt = constrain(
        now-lastFrame,5UL,80UL);

    tx = x;
    ty = y;
    lastFrame = now;

    if (fabsf(dx)>500 || fabsf(dy)>500)
        return;

    travel += fabsf(dx)+fabsf(dy);

    // Keep two-finger scroll locked until all fingers lift.
    if (scrollMode && !left) {

        if (maxFingers == 2 && n == 1)
            return;

        if (maxFingers == 1)
            scrollAxis = 1;

        if (!scrollAxis &&
            fabsf(dx)+fabsf(dy)>12) {

            scrollAxis =
                fabsf(dx)>fabsf(dy) ? 2 : 1;
        }

        float h = scrollAxis == 2
                  ? -dx/SCROLL_V4 : 0;

        float v = scrollAxis == 1
                  ? dy/SCROLL_V4 : 0;

        sx += h;
        sy += v;

        vx = 0.65f*vx +
             0.35f*h*16.0f/dt;

        vy = 0.65f*vy +
             0.35f*v*16.0f/dt;

        emitScroll(left);
        return;
    }

    // One-finger mouse acceleration.
    if (n == 1) {
        float speed =
            (fabsf(dx)+fabsf(dy))/dt;

        float gain =
            0.35f + fminf(speed*0.035f,0.55f);

        mx += dx*gain;
        my -= dy*gain;

        int ix = constrain((int)mx,-127,127);
        int iy = constrain((int)my,-127,127);

        mx -= ix;
        my -= iy;

        if (ix || iy)
            sendMouse(left,ix,iy,0);
    }
}

void processPacket(const RemotePacket& p);


void processPacket(const RemotePacket& p) {
    if (p.len < 2) return;

    const uint8_t* d = p.data;
    uint8_t buttons = d[1];
    uint8_t changed = buttons ^ previousButtons;

    if (changed) {
        NIMBLE_LOGI("BRIDGE","BUTTONS=%02X",buttons);
    }

    previousButtons = buttons;

    // Native Siri and normal media buttons.
    if (changed & 0x1E)
        sendMedia(buttons);

    if (changed & 0x10) {
        // Siri temporarily disabled.

        NIMBLE_LOGI("BRIDGE","SIRI %s",
            (buttons & 0x10) ? "DOWN" : "UP");
    }

    // Menu and TV use release-based click counting.
    if (changed & 0x20)
        updateClick(0,(buttons & 0x20) != 0);

    if (changed & 0x01)
        updateClick(1,(buttons & 0x01) != 0);

    if (dpadMode)
        processDpad(p,buttons,changed);
    else
        processTrackpad(p,buttons,changed);
}

// BAS 1.1: Flags=0, Power State uint16 little-endian; no optional fields.
static NimBLECharacteristic* powerStatusChr = nullptr;
static std::atomic<unsigned> powerHostReads{0};
static std::atomic<int> powerHostSubscription{-1};
static uint16_t publishedPower = 0x0005; // Battery present; wired source unknown.
static bool powerHostConnected = false;

class PowerStatusCallbacks : public NimBLECharacteristicCallbacks {
    void onRead(NimBLECharacteristic*, NimBLEConnInfo&) override {
        powerHostReads.fetch_add(1);
    }
    void onSubscribe(NimBLECharacteristic*, NimBLEConnInfo&, uint16_t value) override {
        powerHostSubscription.store(value);
    }
};
static PowerStatusCallbacks powerStatusCallbacks;

// Only these two raw values have been verified by plug/unplug on this A1962.
// Other values (including untested full-charge states) remain unknown.
static uint16_t powerStateForRaw(int raw) {
    if (raw == 0xAB) return 0x0023; // present, wired, charging
    if (raw == 0xAF) return 0x0041; // present, no wired power, discharging
    return 0x0005;
}

void publishPower(int raw, bool reconnect = false) {
    uint16_t state = powerStateForRaw(raw);
    bool changed = state != publishedPower;
    if (!changed && !reconnect) return;
    publishedPower = state;
    uint8_t value[3] = {0, uint8_t(state), uint8_t(state >> 8)};
    powerStatusChr->setValue(value, sizeof(value));
    bool host = hostConnected();
    bool sent = host && powerStatusChr->notify();
    NIMBLE_LOGI("BRIDGE", "POWER BAS RAW=%d VALUE=00 %02X %02X HOST=%d SEND=%d",
        raw, value[1], value[2], host, sent);
}

void setupHID() {
    server = NimBLEDevice::createServer();

    hid = new NimBLEHIDDevice(server);
    hid->setManufacturer("MCubed");
    hid->setPnp(0x02,0x303A,0x0000,0x0200);
    hid->setHidInfo(0x00,0x02);
    hid->setReportMap(reportMap, sizeof(reportMap));

    mouseReport = hid->getInputReport(1);
    keyboardReport = hid->getInputReport(2);
    mediaReport = hid->getInputReport(3);

    uint8_t zero[8] = {};
    mouseReport->setValue(zero,5);
    keyboardReport->setValue(zero,8);
    mediaReport->setValue(zero,1);

    powerStatusChr = hid->getBatteryService()->createCharacteristic(
        NimBLEUUID(uint16_t(0x2BED)), NIMBLE_PROPERTY::READ | NIMBLE_PROPERTY::NOTIFY);
    uint8_t unknownPower[3] = {0, 0x05, 0};
    powerStatusChr->setValue(unknownPower, sizeof(unknownPower));
    powerStatusChr->setCallbacks(&powerStatusCallbacks);

    server->advertiseOnDisconnect(true);
    server->start();

    auto adv = NimBLEDevice::getAdvertising();
    adv->setName("OpenSiriRemote");
    adv->setAppearance(HID_MOUSE);
    adv->addServiceUUID(hid->getHidService()->getUUID());
    adv->start();

    NIMBLE_LOGI("BRIDGE","HID advertising started");
}




// Charging investigation: measured remote state to standard BAS 1.1.
static NimBLERemoteCharacteristic* remotePowerChr = nullptr;
static std::atomic<int> pendingPower{-1};
static uint32_t powerLastRead = 0;
static int latestPower = -1;

void onPower(NimBLERemoteCharacteristic*, uint8_t* data,
             size_t len, bool) {
    // Keep callbacks short; invalid lengths are reported by the main loop.
    pendingPower.store(len == 1 ? int(data[0]) : 256);
}

void readRemotePower() {
    powerLastRead = millis();
    if (!client || !client->isConnected() || !remotePowerChr ||
        !remotePowerChr->canRead()) return;
    auto value = remotePowerChr->readValue();
    if (value.size() == 1) {
        latestPower = value.data()[0];
        publishPower(latestPower);
        NIMBLE_LOGI("BRIDGE", "POWER READ t=%lu RAW=%02X",
                    (unsigned long)millis(), value.data()[0]);
    } else {
        latestPower = -1;
        publishPower(latestPower);
        NIMBLE_LOGI("BRIDGE", "POWER READ INVALID LEN=%u",
                    (unsigned)value.size());
    }
}

void setupRemotePower(NimBLERemoteService* service) {
    remotePowerChr = service->getCharacteristic("2A1A");
    if (!remotePowerChr) {
        NIMBLE_LOGI("BRIDGE", "POWER 2A1A NOT FOUND");
        return;
    }
    NIMBLE_LOGI("BRIDGE", "POWER 2A1A READ=%d NOTIFY=%d INDICATE=%d",
        remotePowerChr->canRead(), remotePowerChr->canNotify(),
        remotePowerChr->canIndicate());
    readRemotePower();
    if (remotePowerChr->canNotify() || remotePowerChr->canIndicate()) {
        bool ok = remotePowerChr->subscribe(remotePowerChr->canNotify(), onPower);
        NIMBLE_LOGI("BRIDGE", "POWER SUBSCRIBE=%s", ok ? "OK" : "FAILED");
    }
}

void servicePower() {
    unsigned reads = powerHostReads.exchange(0);
    int sub = powerHostSubscription.exchange(-1);
    if (reads) NIMBLE_LOGI("BRIDGE", "POWER HOST READ COUNT=%u", reads);
    if (sub >= 0) NIMBLE_LOGI("BRIDGE", "POWER HOST SUBSCRIBE=%d", sub);
    bool host = hostConnected();
    bool reconnect = host && !powerHostConnected;
    powerHostConnected = host;
    if (!client || !client->isConnected()) {
        remotePowerChr = nullptr;
        pendingPower.store(-1);
        latestPower = -1;
        publishPower(latestPower, reconnect);
        return;
    }
    int raw = pendingPower.exchange(-1);
    if (raw >= 0 && raw <= 255) {
        latestPower = raw;
        NIMBLE_LOGI("BRIDGE", "POWER EVENT t=%lu RAW=%02X",
                    (unsigned long)millis(), raw);
    } else if (raw == 256) {
        latestPower = -1;
        NIMBLE_LOGI("BRIDGE", "POWER EVENT INVALID LENGTH");
    }
    publishPower(latestPower, reconnect);
    uint32_t now = millis();
    if (remotePowerChr && now-powerLastRead >= 10000 &&
        !touching && !previousButtons && now-lastFrame >= 1000 &&
        uxQueueMessagesWaiting(inputQueue) == 0) readRemotePower();
}

#define BATTERY_V050 1

static std::atomic<int> pendingBattery{-1};

static int remoteBatteryLevel = -1;
static bool batteryHostConnected = false;

static NimBLERemoteCharacteristic*
    remoteBatteryChr = nullptr;

static uint32_t batteryLastRead = 0;

static constexpr uint32_t BATTERY_POLL_MS = 60000;

void onBattery(
    NimBLERemoteCharacteristic* chr,
    uint8_t* data,
    size_t len,
    bool isNotify
) {
    if (len == 1 && data[0] <= 100) {
        pendingBattery.store(data[0]);
    }
}

void readRemoteBattery() {
    if (!client || !client->isConnected() ||
        !remoteBatteryChr) return;

    batteryLastRead = millis();

    if (!remoteBatteryChr->canRead())
        return;

    auto value = remoteBatteryChr->readValue();

    if (value.size() == 1 &&
        value.data()[0] <= 100) {

        pendingBattery.store(value.data()[0]);

    } else {
        NIMBLE_LOGI("BRIDGE",
            "BATTERY READ FAILED");
    }
}

void setupRemoteBattery() {
    remoteBatteryChr = nullptr;

    if (!client || !client->isConnected())
        return;

    auto batteryService =
        client->getService("180F");

    if (!batteryService) {
        NIMBLE_LOGI("BRIDGE",
            "BATTERY SERVICE NOT FOUND");
        return;
    }

    setupRemotePower(batteryService);

    remoteBatteryChr =
        batteryService->getCharacteristic("2A19");

    if (!remoteBatteryChr) {
        NIMBLE_LOGI("BRIDGE",
            "BATTERY LEVEL NOT FOUND");
        return;
    }

    readRemoteBattery();

    if (remoteBatteryChr->canNotify()) {
        bool ok =
            remoteBatteryChr->subscribe(
                true,onBattery);

        NIMBLE_LOGI("BRIDGE",
            "BATTERY SUBSCRIBE=%s",
            ok ? "OK" : "FAILED");
    }
}

void serviceBattery() {
    bool host = hostConnected();

    int level = pendingBattery.exchange(-1);

    bool changed =
        level >= 0 &&
        level != remoteBatteryLevel;

    if (changed) {
        remoteBatteryLevel = level;

        NIMBLE_LOGI("BRIDGE",
            "BATTERY=%d%%",
            remoteBatteryLevel);
    }

    // Publish only a valid measured value.
    if (remoteBatteryLevel >= 0 &&
        (changed ||
        (host && !batteryHostConnected))) {

        hid->setBatteryLevel(
            (uint8_t)remoteBatteryLevel,host);

        NIMBLE_LOGI("BRIDGE",
            "BATTERY SYNC=%d%% HOST=%d",
            remoteBatteryLevel,host);
    }

    batteryHostConnected = host;

    // Poll only when the remote is idle.
    if (!client || !client->isConnected() ||
        !remoteBatteryChr)
        return;

    uint32_t now = millis();

    if (now-batteryLastRead >= BATTERY_POLL_MS &&
        !touching &&
        !previousButtons &&
        now-lastFrame >= 1000 &&
        uxQueueMessagesWaiting(inputQueue) == 0) {

        readRemoteBattery();
    }
}

#define RECONNECT_V048 1

bool remoteFailed() {
    if (client) {
        NimBLEDevice::deleteClient(client);
        client = nullptr;
    }
    return false;
}

bool connectRemote() {
    latestPower = -1;
    publishPower(latestPower);
    remotePowerChr = nullptr;
    pendingPower.store(-1);
    remoteBatteryChr = nullptr;
    pendingBattery.store(-1);
    NimBLEScan* scan = NimBLEDevice::getScan();

    bool connected = false;

    int bonds = NimBLEDevice::getNumBonds();

    NIMBLE_LOGI("BRIDGE","BONDS=%d",bonds);

    // Try the stored remote identity first.
    for (int i=0; i<bonds; ++i) {
        NimBLEAddress peer =
            NimBLEDevice::getBondedAddress(i);


        if (peer.toString() != TARGET)
            continue;

        client = NimBLEDevice::createClient();
        if (!client) return false;

        NIMBLE_LOGI("BRIDGE","DIRECT RECONNECT");

        connected = client->connect(peer);

        if (connected) {
            NIMBLE_LOGI("BRIDGE","DIRECT CONNECT OK");
            break;
        }

        NIMBLE_LOGI("BRIDGE","DIRECT CONNECT FAILED");
        remoteFailed();
    }

    // Fall back to the existing discovery method.
    if (!connected) {
        scan->setActiveScan(true);
        scan->setMaxResults(100);
        scan->clearResults();

        NIMBLE_LOGI("BRIDGE","SCAN START");

        auto results = scan->getResults(5000);

        NIMBLE_LOGI("BRIDGE","SCAN COUNT=%d",
            results.getCount());

        const NimBLEAdvertisedDevice* target = nullptr;

        for (int i=0; i<results.getCount(); ++i) {
            auto dev = results.getDevice(i);
            auto addr = dev->getAddress().toString();


            if (addr == TARGET) {
                target = dev;
                break;
            }
        }

        if (!target) {
            NIMBLE_LOGI("BRIDGE","TARGET NOT FOUND");
            scan->clearResults();
            return false;
        }

        client = NimBLEDevice::createClient();

        if (!client) {
            scan->clearResults();
            return false;
        }

        connected = client->connect(target);
        scan->clearResults();

        if (!connected) {
            NIMBLE_LOGI("BRIDGE","SCAN CONNECT FAILED");
            return remoteFailed();
        }
    }

    NIMBLE_LOGI("BRIDGE","REMOTE CONNECTED");

    bool secure = client->secureConnection();
    NIMBLE_LOGI("BRIDGE","[SECURITY] %s",
                  secure ? "OK" : "FAILED");

    auto service = client->getService("1812");

    if (!service) {
        NIMBLE_LOGI("BRIDGE","[HID] Service not found");
        return remoteFailed();
    }

    NimBLERemoteCharacteristic* input = nullptr;
    NimBLERemoteCharacteristic* feature = nullptr;

    for (auto chr : service->getCharacteristics(true)) {
        NIMBLE_LOGI("BRIDGE","[GATT] %s Handle=%04X",
                      chr->getUUID().toString().c_str(),
                      chr->getHandle());

        if (chr->getUUID() != NimBLEUUID("2A4D")) {
            continue;
        }

        auto desc = chr->getDescriptor(NimBLEUUID("2908"));

        if (!desc) {
            NIMBLE_LOGI("BRIDGE","[REPORT] No reference descriptor");
            continue;
        }

        auto value = desc->readValue();

        if (value.size() < 2) {
            NIMBLE_LOGI("BRIDGE","[REPORT] Invalid reference");
            continue;
        }

        uint8_t id = value.data()[0];
        uint8_t type = value.data()[1];

        NIMBLE_LOGI("BRIDGE","[REPORT] ID=%02X TYPE=%02X",
                      id, type);

        if (id == 0xFC && type == 0x01) {
            input = chr;
        }

        if (id == 0xF0 && type == 0x03) {
            feature = chr;
        }
    }

    if (!input || !feature) {
        NIMBLE_LOGI("BRIDGE","[HID] Required reports not found");
        return remoteFailed();
    }

    if (!input->canNotify()
        || !input->subscribe(true, onInput)) {
        NIMBLE_LOGI("BRIDGE","[HID] Subscribe failed");
        return remoteFailed();
    }

    NIMBLE_LOGI("BRIDGE","[HID] FC notification subscribed");

    uint8_t enable = 0xAF;

    if (!feature->canWrite()
        && !feature->canWriteNoResponse()) {
        NIMBLE_LOGI("BRIDGE","[HID] Feature not writable");
        return remoteFailed();
    }

    bool ok = feature->writeValue(
        &enable, 1, feature->canWrite()
    );

    NIMBLE_LOGI("BRIDGE","[HID] Enable input: %s",
                  ok ? "OK" : "FAILED");

    if (ok) {
        NIMBLE_LOGI("BRIDGE","[READY] Touch the remote");
        setupRemoteBattery();
    }

    return ok ? true : remoteFailed();
}



void setup() {
    Serial.begin(115200);
    delay(1000);

    inputQueue = xQueueCreate(64,sizeof(RemotePacket));

    if (!inputQueue) {
        NIMBLE_LOGE("BRIDGE","Queue allocation failed");
        while (true) delay(1000);
    }

    NimBLEDevice::init("OpenSiriRemote");

    NimBLEDevice::setSecurityAuth(true,false,true);
    NimBLEDevice::setSecurityIOCap(
        BLE_HS_IO_NO_INPUT_OUTPUT
    );

    setupHID();

    NIMBLE_LOGI("BRIDGE","RemoteBridge v0.5.1 ready");
}

void loop() {
    serviceV4();
    serviceBattery();
    servicePower();
    static bool lastHost = false;

    bool host = hostConnected();

    if (host != lastHost) {
        NIMBLE_LOGI("BRIDGE","HOST %s",
                    host ? "CONNECTED" : "DISCONNECTED");

        releaseAll();
        lastHost = host;
    }

    if (!client || !client->isConnected()) {

        if (client) {
            releaseAll();
            NimBLEDevice::deleteClient(client);
            client = nullptr;
        }

        xQueueReset(inputQueue);

        if (!connectRemote()) {
            if (client && client->isConnected())
                client->disconnect();

            delay(1000);
            return;
        }

        NIMBLE_LOGI("BRIDGE","SIRI REMOTE CONNECTED");
    }

    RemotePacket packet;

    if (xQueueReceive(inputQueue,&packet,
                      pdMS_TO_TICKS(20)) == pdTRUE) {
        processPacket(packet);
    }
}
