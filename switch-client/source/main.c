// Switch Lite -> Mac controller bridge, Switch-side homebrew client.
//
// Reads the pad each frame and sends it as one full-state UDP packet (see protocol.rs for
// the shared wire format), rather than per-button change packets: a dropped UDP packet
// just means the next tick re-asserts the truth, so nothing can get stuck held down.
//
// Setup screens (Mac IP, pairing code) support both D-pad entry (now with hold-to-repeat)
// and tapping a touchscreen numpad, whichever's faster for the player.
//
// Build with devkitPro (dkp-pacman -S switch-dev), then `make`, and copy the resulting .nro
// to /switch/ on the SD card.

#include <switch.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <arpa/inet.h>
#include <sys/socket.h>
#include <unistd.h>

#define STATE_MAGIC 0xC5
#define HELLO_MAGIC 0xC6
#define PROTOCOL_VERSION 1
#define DEFAULT_PORT 58123
#define HELLO_RETRY_MS 500
#define HELLO_TIMEOUT_S 30

// Native touch coordinate space on every Switch model, regardless of handheld screen size.
#define TOUCH_SCREEN_WIDTH 1280
#define TOUCH_SCREEN_HEIGHT 720

enum {
    BTN_UP    = 1 << 0,
    BTN_DOWN  = 1 << 1,
    BTN_LEFT  = 1 << 2,
    BTN_RIGHT = 1 << 3,
    BTN_MINUS = 1 << 4,
    BTN_PLUS  = 1 << 5,
    BTN_L3    = 1 << 6,
    BTN_R3    = 1 << 7,
    BTN_L     = 1 << 8,
    BTN_R     = 1 << 9,
    BTN_ZL    = 1 << 10,
    BTN_ZR    = 1 << 11,
    BTN_A     = 1 << 12,
    BTN_B     = 1 << 13,
    BTN_X     = 1 << 14,
    BTN_Y     = 1 << 15,
};

static PadState pad;

// Mirrors ControllerState::encode() in protocol.rs byte-for-byte.
static void encodeState(uint8_t out[14], uint16_t seq, uint16_t buttons,
                         int16_t lx, int16_t ly, int16_t rx, int16_t ry) {
    out[0] = STATE_MAGIC;
    out[1] = PROTOCOL_VERSION;
    out[2] = seq & 0xFF;       out[3] = (seq >> 8) & 0xFF;
    out[4] = buttons & 0xFF;   out[5] = (buttons >> 8) & 0xFF;
    out[6] = lx & 0xFF;        out[7] = (lx >> 8) & 0xFF;
    out[8] = ly & 0xFF;        out[9] = (ly >> 8) & 0xFF;
    out[10] = rx & 0xFF;       out[11] = (rx >> 8) & 0xFF;
    out[12] = ry & 0xFF;       out[13] = (ry >> 8) & 0xFF;
}

static uint16_t readButtons(void) {
    u64 held = padGetButtons(&pad);
    uint16_t out = 0;
    if (held & HidNpadButton_Up) out |= BTN_UP;
    if (held & HidNpadButton_Down) out |= BTN_DOWN;
    if (held & HidNpadButton_Left) out |= BTN_LEFT;
    if (held & HidNpadButton_Right) out |= BTN_RIGHT;
    if (held & HidNpadButton_Minus) out |= BTN_MINUS;
    if (held & HidNpadButton_Plus) out |= BTN_PLUS;
    if (held & HidNpadButton_StickL) out |= BTN_L3;
    if (held & HidNpadButton_StickR) out |= BTN_R3;
    if (held & HidNpadButton_L) out |= BTN_L;
    if (held & HidNpadButton_R) out |= BTN_R;
    if (held & HidNpadButton_ZL) out |= BTN_ZL;
    if (held & HidNpadButton_ZR) out |= BTN_ZR;
    if (held & HidNpadButton_A) out |= BTN_A;
    if (held & HidNpadButton_B) out |= BTN_B;
    if (held & HidNpadButton_X) out |= BTN_X;
    if (held & HidNpadButton_Y) out |= BTN_Y;
    return out;
}

// ---------------------------------------------------------------------------
// D-pad hold-to-repeat, for the setup screens. A tap always ticks once
// immediately; holding past the initial delay repeats at a fixed interval
// so dialing in a full IP address doesn't need 255 individual presses.
// ---------------------------------------------------------------------------

#define REPEAT_INITIAL_DELAY_NS 350000000ULL  // hold this long before repeating
#define REPEAT_INTERVAL_NS      80000000ULL   // then repeat this often

typedef struct {
    bool active;
    u64 startTick;
    u64 lastTick;
} RepeatState;

static bool repeatTick(RepeatState *rs, bool held, bool down) {
    u64 now = armGetSystemTick();
    if (down) {
        rs->active = true;
        rs->startTick = now;
        rs->lastTick = now;
        return true;
    }
    if (!held || !rs->active) {
        rs->active = false;
        return false;
    }
    if (armTicksToNs(now - rs->startTick) >= REPEAT_INITIAL_DELAY_NS &&
        armTicksToNs(now - rs->lastTick) >= REPEAT_INTERVAL_NS) {
        rs->lastTick = now;
        return true;
    }
    return false;
}

// ---------------------------------------------------------------------------
// Touchscreen numpad for the setup screens: tap a digit, "<-" to back up,
// "OK" to confirm. Button geometry is in native touch coordinates (always
// 1280x720), not console text cells, so it doesn't depend on font size.
// Untested on real hardware — built against libnx's documented touch API,
// but the exact tap regions may need a pixel nudge once tried on a Switch.
// ---------------------------------------------------------------------------

typedef struct {
    s32 x0, y0, x1, y1;
    const char *label;
    int value; // 0-9 = digit, -1 = OK, -2 = backspace
} TouchButton;

#define NUMPAD_COLS 3
#define NUMPAD_BUTTON_W 160
#define NUMPAD_BUTTON_H 80
#define NUMPAD_ORIGIN_X 460
#define NUMPAD_ORIGIN_Y 260
#define NUMPAD_COUNT 12

static void buildNumpad(TouchButton out[NUMPAD_COUNT]) {
    static const char *labels[NUMPAD_COUNT] = {
        "1", "2", "3", "4", "5", "6", "7", "8", "9", "<-", "0", "OK",
    };
    static const int values[NUMPAD_COUNT] = {
        1, 2, 3, 4, 5, 6, 7, 8, 9, -2, 0, -1,
    };
    for (int i = 0; i < NUMPAD_COUNT; i++) {
        int row = i / NUMPAD_COLS;
        int col = i % NUMPAD_COLS;
        out[i].x0 = NUMPAD_ORIGIN_X + col * NUMPAD_BUTTON_W;
        out[i].y0 = NUMPAD_ORIGIN_Y + row * NUMPAD_BUTTON_H;
        out[i].x1 = out[i].x0 + NUMPAD_BUTTON_W - 8;
        out[i].y1 = out[i].y0 + NUMPAD_BUTTON_H - 8;
        out[i].label = labels[i];
        out[i].value = values[i];
    }
}

static void printNumpad(const TouchButton buttons[NUMPAD_COUNT], int row) {
    // Console cells are roughly 16px wide / 16px tall on the default font,
    // so this maps touch-space button positions to an approximate text
    // position. Good enough for a tappable label; not pixel-exact.
    for (int i = 0; i < NUMPAD_COUNT; i++) {
        int col = (buttons[i].x0 - NUMPAD_ORIGIN_X) / NUMPAD_BUTTON_W;
        int r = row + (buttons[i].y0 - NUMPAD_ORIGIN_Y) / NUMPAD_BUTTON_H;
        int c = 30 + col * 10;
        printf("\x1b[%d;%dH[ %-2s ]", r, c, buttons[i].label);
    }
}

// Returns the value of a newly-tapped button (edge-triggered: a finger held
// down doesn't repeat-fire), or -100 when nothing was just tapped.
static int pollTouchTap(const TouchButton *buttons, int count, bool *wasTouching) {
    HidTouchScreenState state = {0};
    bool touching = hidGetTouchScreenStates(&state, 1) > 0 && state.count > 0;

    int result = -100;
    if (touching && !*wasTouching) {
        s32 x = state.touches[0].x;
        s32 y = state.touches[0].y;
        for (int i = 0; i < count; i++) {
            const TouchButton *b = &buttons[i];
            if (x >= b->x0 && x < b->x1 && y >= b->y0 && y < b->y1) {
                result = b->value;
                break;
            }
        }
    }
    *wasTouching = touching;
    return result;
}

// Single tap target for the streaming screen: touch it to disconnect, the
// same as holding +/- together, for players who'd rather not reach both
// shoulder-area buttons mid-game.
static const TouchButton kDisconnectButton = {
    .x0 = 1040, .y0 = 20, .x1 = 1260, .y1 = 80, .label = "Disconnect", .value = 1,
};

// Turns the screen off to save battery once the player's just using the
// handheld as a controller (e.g. the game is on a Mac display). This is the
// LCD backlight directly (lbl service), not sleep - input keeps streaming
// the whole time. Touching anywhere wakes it back up, since a precise
// button target isn't visible once the backlight is off.
static const TouchButton kScreenOffButton = {
    .x0 = 800, .y0 = 20, .x1 = 1020, .y1 = 80, .label = "Screen Off", .value = 1,
};

// Broadcasts Hello packets to ipAddress:DEFAULT_PORT until the Mac receiver acknowledges
// the pairing code, or the player cancels with B.
static int pairWithReceiver(int sock, const char *ipAddress, const char *code) {
    struct sockaddr_in remote;
    memset(&remote, 0, sizeof(remote));
    remote.sin_family = AF_INET;
    remote.sin_port = htons(DEFAULT_PORT);
    inet_aton(ipAddress, &remote.sin_addr);

    uint8_t hello[6] = { HELLO_MAGIC, PROTOCOL_VERSION, code[0], code[1], code[2], code[3] };

    struct timeval tv = { .tv_sec = 0, .tv_usec = HELLO_RETRY_MS * 1000 };
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    u64 startTick = armGetSystemTick();
    while (armTicksToNs(armGetSystemTick() - startTick) < (u64)HELLO_TIMEOUT_S * 1000000000ULL) {
        padUpdate(&pad);
        if (padGetButtonsDown(&pad) & HidNpadButton_B) return -1;

        sendto(sock, hello, sizeof(hello), 0, (struct sockaddr *)&remote, sizeof(remote));

        uint8_t reply;
        struct sockaddr_in from;
        socklen_t fromLen = sizeof(from);
        int n = recvfrom(sock, &reply, 1, 0, (struct sockaddr *)&from, &fromLen);
        if (n == 1 && reply == 0x01) return 0;
        if (n == 1 && reply == 0x00) {
            printf("\x1b[22;1HReceiver rejected the code. Check it matches and retry.");
            consoleUpdate(NULL);
        }
    }
    return -1;
}

int main(int argc, char *argv[]) {
    socketInitializeDefault();
    consoleInit(NULL);

    padConfigureInput(1, HidNpadStyleSet_NpadStandard);
    padInitializeDefault(&pad);
    hidInitializeTouchScreen();
    appletSetScreenShotPermission(0);
    lblInitialize();

    u8 ipBlocks[4] = { 192, 168, 1, 255 };
    u8 currentBlock = 0;
    bool ipBlockTyped[4] = { false, false, false, false }; // has this block been typed fresh?
    u8 codeDigits[4] = { 0, 0, 0, 0 };
    u8 currentDigit = 0;

    TouchButton numpad[NUMPAD_COUNT];
    buildNumpad(numpad);
    bool wasTouching = false;

    printf("\x1b[1;1H|------------------------------------------------|");
    printf("\x1b[2;1H|   Switch Lite -> Mac Controller Bridge         |");
    printf("\x1b[3;1H|------------------------------------------------|");
    printf("\x1b[5;1HEnter your Mac's local IP address below.");
    printf("\x1b[6;1HDPAD left/right selects a block, up/down changes it (hold to speed up),");
    printf("\x1b[7;1Hor tap the numpad: digits type into the selected block, OK moves on.");
    printNumpad(numpad, 9);

    int sock = socket(AF_INET, SOCK_DGRAM, 0);

    RepeatState upRepeat = {0}, downRepeat = {0};

    while (appletMainLoop()) {
        padUpdate(&pad);
        u64 kHeld = padGetButtons(&pad);
        u64 kDown = padGetButtonsDown(&pad);

        printf("\x1b[8;1HMac IP: ");
        for (int i = 0; i < 4; i++) {
            if (i == currentBlock) printf("[%3d]", ipBlocks[i]);
            else printf(" %3d ", ipBlocks[i]);
            if (i < 3) printf(".");
        }
        printf("   \x1b[K");
        consoleUpdate(NULL);

        if (repeatTick(&upRepeat, kHeld & HidNpadButton_Up, kDown & HidNpadButton_Up)) {
            ipBlocks[currentBlock]++;
            ipBlockTyped[currentBlock] = false;
        }
        if (repeatTick(&downRepeat, kHeld & HidNpadButton_Down, kDown & HidNpadButton_Down)) {
            ipBlocks[currentBlock]--;
            ipBlockTyped[currentBlock] = false;
        }
        if (kDown & HidNpadButton_Right && currentBlock < 3) currentBlock++;
        if (kDown & HidNpadButton_Left && currentBlock > 0) currentBlock--;
        if (kDown & HidNpadButton_A) break;

        int tap = pollTouchTap(numpad, NUMPAD_COUNT, &wasTouching);
        if (tap >= 0) {
            // Typing a fresh digit replaces the block; typing again appends,
            // like a normal numeric keypad (1, then 9, then 2 -> 192).
            int current = ipBlockTyped[currentBlock] ? ipBlocks[currentBlock] : 0;
            int next = current * 10 + tap;
            if (next <= 255) {
                ipBlocks[currentBlock] = (u8)next;
                ipBlockTyped[currentBlock] = true;
            }
        } else if (tap == -2) { // backspace: clear this block, or step back
            if (ipBlockTyped[currentBlock] && ipBlocks[currentBlock] != 0) {
                ipBlocks[currentBlock] /= 10;
            } else if (currentBlock > 0) {
                currentBlock--;
            }
        } else if (tap == -1) { // OK: advance, or finish on the last block
            if (currentBlock < 3) {
                currentBlock++;
            } else {
                break;
            }
        }
    }

    char macIp[16];
    snprintf(macIp, sizeof(macIp), "%d.%d.%d.%d", ipBlocks[0], ipBlocks[1], ipBlocks[2], ipBlocks[3]);

    printf("\x1b[10;1HNow enter the pairing code shown by the Mac receiver.");
    printf("\x1b[11;1HDPAD left/right selects a digit, up/down changes it, or tap a digit below.");
    printNumpad(numpad, 9);

    while (appletMainLoop()) {
        padUpdate(&pad);
        u64 kHeld = padGetButtons(&pad);
        u64 kDown = padGetButtonsDown(&pad);

        printf("\x1b[13;1HCode: ");
        for (int i = 0; i < 4; i++) {
            if (i == currentDigit) printf("[%d]", codeDigits[i]);
            else printf("%d", codeDigits[i]);
        }
        printf("   \x1b[K");
        consoleUpdate(NULL);

        if (repeatTick(&upRepeat, kHeld & HidNpadButton_Up, kDown & HidNpadButton_Up)) {
            codeDigits[currentDigit] = (codeDigits[currentDigit] + 1) % 10;
        }
        if (repeatTick(&downRepeat, kHeld & HidNpadButton_Down, kDown & HidNpadButton_Down)) {
            codeDigits[currentDigit] = (codeDigits[currentDigit] + 9) % 10;
        }
        if (kDown & HidNpadButton_Right && currentDigit < 3) currentDigit++;
        if (kDown & HidNpadButton_Left && currentDigit > 0) currentDigit--;
        if (kDown & HidNpadButton_A) break;

        // A PIN-style numpad: tapping a digit sets it and auto-advances,
        // same as typing a PIN on a phone.
        int tap = pollTouchTap(numpad, NUMPAD_COUNT, &wasTouching);
        if (tap >= 0) {
            codeDigits[currentDigit] = (u8)tap;
            if (currentDigit < 3) currentDigit++;
        } else if (tap == -2 && currentDigit > 0) {
            currentDigit--;
        } else if (tap == -1) {
            break;
        }
    }

    char code[5];
    for (int i = 0; i < 4; i++) code[i] = '0' + (codeDigits[i] % 10);
    code[4] = '\0';

    printf("\x1b[19;1HPairing with %s using code %s...", macIp, code);
    consoleUpdate(NULL);

    if (pairWithReceiver(sock, macIp, code) != 0) {
        printf("\x1b[20;1HPairing failed or cancelled. Restart the app to retry.");
        consoleUpdate(NULL);
        svcSleepThread(3000000000ULL);
        goto cleanup;
    }

    printf("\x1b[20;1HPaired. Streaming input, press +/- together or tap Disconnect to quit.");
    printf("\x1b[1;37H[ Screen Off ]  [ Disconnect ]");
    consoleUpdate(NULL);

    struct sockaddr_in remote;
    memset(&remote, 0, sizeof(remote));
    remote.sin_family = AF_INET;
    remote.sin_port = htons(DEFAULT_PORT);
    inet_aton(macIp, &remote.sin_addr);

    wasTouching = false; // fresh edge-detection state for this screen
    bool screenOn = true;
    uint16_t seq = 0;
    while (appletMainLoop()) {
        padUpdate(&pad);
        u64 held = padGetButtons(&pad);
        if ((held & HidNpadButton_Plus) && (held & HidNpadButton_Minus)) break;

        // One touch read per frame, checked against exactly one target, so a
        // single tap can't be "seen" by more than one button this frame.
        HidTouchScreenState touch = {0};
        bool touching = hidGetTouchScreenStates(&touch, 1) > 0 && touch.count > 0;
        bool tapped = touching && !wasTouching;
        wasTouching = touching;

        if (tapped) {
            if (!screenOn) {
                lblSwitchBacklightOn(0);
                screenOn = true;
            } else {
                s32 x = touch.touches[0].x, y = touch.touches[0].y;
                bool hitDisconnect = x >= kDisconnectButton.x0 && x < kDisconnectButton.x1 &&
                                      y >= kDisconnectButton.y0 && y < kDisconnectButton.y1;
                bool hitScreenOff = x >= kScreenOffButton.x0 && x < kScreenOffButton.x1 &&
                                     y >= kScreenOffButton.y0 && y < kScreenOffButton.y1;
                if (hitDisconnect) break;
                if (hitScreenOff) {
                    lblSwitchBacklightOff(0);
                    screenOn = false;
                }
            }
        }

        HidAnalogStickState lStick = padGetStickPos(&pad, 0);
        HidAnalogStickState rStick = padGetStickPos(&pad, 1);

        uint8_t packet[14];
        encodeState(packet, seq++, readButtons(), lStick.x, lStick.y, rStick.x, rStick.y);
        sendto(sock, packet, sizeof(packet), 0, (struct sockaddr *)&remote, sizeof(remote));

        // ~60Hz: plenty for buttons/sticks, and well inside OJD's 8ms-per-frame floor.
        svcSleepThread(16000000ULL);
    }

cleanup:
    lblSwitchBacklightOn(0); // never leave the console dark on the way out
    lblExit();
    close(sock);
    socketExit();
    consoleExit(NULL);
    return 0;
}
