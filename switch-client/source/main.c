// Switch Lite -> Mac controller bridge, Switch-side homebrew client.
//
// Reads the pad each frame and sends it as one full-state UDP packet (see protocol.rs for
// the shared wire format), rather than per-button change packets: a dropped UDP packet
// just means the next tick re-asserts the truth, so nothing can get stuck held down.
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
#define CONFIG_PATH "sdmc:/switch/switch-lite-controller.cfg"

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

// Set from the applet hook callback when the console wakes from sleep. Wi-Fi gets torn
// down during sleep, so the streaming loop has to notice this and re-pair - otherwise it
// just keeps sending into a dead socket until the player force-quits and relaunches.
static volatile bool s_needsReconnect = false;

static void onAppletHook(AppletHookType hook, void *param) {
    (void)param;
    if (hook == AppletHookType_OnResume) {
        s_needsReconnect = true;
    }
}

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

// Loads the IP/code used on the last successful pairing, if any. Leaves ipBlocks and
// codeDigits untouched (caller's defaults stand) when there's no saved file or it's
// malformed - a corrupt or missing config is never fatal here.
static void loadLastConnection(u8 ipBlocks[4], u8 codeDigits[4]) {
    FILE *f = fopen(CONFIG_PATH, "r");
    if (!f) return;

    u8 ip[4], code[4];
    int n = fscanf(f, "%hhu.%hhu.%hhu.%hhu %1hhu%1hhu%1hhu%1hhu",
                    &ip[0], &ip[1], &ip[2], &ip[3],
                    &code[0], &code[1], &code[2], &code[3]);
    fclose(f);
    if (n != 8) return;

    memcpy(ipBlocks, ip, sizeof(ip));
    memcpy(codeDigits, code, sizeof(code));
}

// Persists the IP/code that just paired successfully, so the next launch defaults to it.
static void saveLastConnection(const u8 ipBlocks[4], const u8 codeDigits[4]) {
    FILE *f = fopen(CONFIG_PATH, "w");
    if (!f) return;
    fprintf(f, "%d.%d.%d.%d %d%d%d%d\n",
            ipBlocks[0], ipBlocks[1], ipBlocks[2], ipBlocks[3],
            codeDigits[0], codeDigits[1], codeDigits[2], codeDigits[3]);
    fclose(f);
}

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
            printf("\x1b[17;1HReceiver rejected the code. Check it matches and retry.");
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
    appletSetScreenShotPermission(0);
    lblInitialize();

    AppletHookCookie appletHookCookie;
    appletHook(&appletHookCookie, onAppletHook, NULL);

    u8 ipBlocks[4] = { 192, 168, 1, 255 };
    u8 currentBlock = 0;
    u8 codeDigits[4] = { 0, 0, 0, 0 };
    u8 currentDigit = 0;

    loadLastConnection(ipBlocks, codeDigits);

    printf("\x1b[1;1H|------------------------------------------------|");
    printf("\x1b[2;1H|   Switch Lite -> Mac Controller Bridge         |");
    printf("\x1b[3;1H|------------------------------------------------|");
    printf("\x1b[5;1HEnter your Mac's local IP address below.");
    printf("\x1b[6;1HDPAD left/right selects a block, up/down changes it (hold to speed up). Defaults to last used.");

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
        }
        if (repeatTick(&downRepeat, kHeld & HidNpadButton_Down, kDown & HidNpadButton_Down)) {
            ipBlocks[currentBlock]--;
        }
        if (kDown & HidNpadButton_Right && currentBlock < 3) currentBlock++;
        if (kDown & HidNpadButton_Left && currentBlock > 0) currentBlock--;
        if (kDown & HidNpadButton_A) break;
    }

    char macIp[16];
    snprintf(macIp, sizeof(macIp), "%d.%d.%d.%d", ipBlocks[0], ipBlocks[1], ipBlocks[2], ipBlocks[3]);

    printf("\x1b[10;1HNow enter the pairing code shown by the Mac receiver.");
    printf("\x1b[11;1HDPAD left/right selects a digit, up/down changes it (hold to speed up).");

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
    }

    char code[5];
    for (int i = 0; i < 4; i++) code[i] = '0' + (codeDigits[i] % 10);
    code[4] = '\0';

    printf("\x1b[15;1HPairing with %s using code %s...", macIp, code);
    consoleUpdate(NULL);

    if (pairWithReceiver(sock, macIp, code) != 0) {
        printf("\x1b[16;1HPairing failed or cancelled. Restart the app to retry.");
        consoleUpdate(NULL);
        svcSleepThread(3000000000ULL);
        goto cleanup;
    }

    saveLastConnection(ipBlocks, codeDigits);

    printf("\x1b[16;1HPaired. Streaming input, press +/- together to quit.");
    printf("\x1b[17;1HHold L3+R3 (press both sticks) to toggle the screen off/on.");
    consoleUpdate(NULL);

    struct sockaddr_in remote;
    memset(&remote, 0, sizeof(remote));
    remote.sin_family = AF_INET;
    remote.sin_port = htons(DEFAULT_PORT);
    inet_aton(macIp, &remote.sin_addr);

    bool screenOn = true;
    bool screenToggleLatched = false; // one toggle per L3+R3 hold, not one per frame
    uint16_t seq = 0;
    while (appletMainLoop()) {
        if (s_needsReconnect) {
            s_needsReconnect = false;

            // Sleep tears down Wi-Fi; the old socket's local port/route is no longer
            // valid, so re-pairing needs a fresh socket, not just a fresh Hello.
            close(sock);
            sock = socket(AF_INET, SOCK_DGRAM, 0);

            printf("\x1b[16;1HWoke from sleep, reconnecting...                              ");
            printf("\x1b[17;1H                                                               ");
            consoleUpdate(NULL);

            if (pairWithReceiver(sock, macIp, code) != 0) {
                printf("\x1b[16;1HReconnect failed or cancelled. Restart the app to retry.");
                consoleUpdate(NULL);
                svcSleepThread(3000000000ULL);
                break;
            }

            printf("\x1b[16;1HPaired. Streaming input, press +/- together to quit.         ");
            printf("\x1b[17;1HHold L3+R3 (press both sticks) to toggle the screen off/on.");
            consoleUpdate(NULL);
        }

        padUpdate(&pad);
        u64 held = padGetButtons(&pad);
        if ((held & HidNpadButton_Plus) && (held & HidNpadButton_Minus)) break;

        bool bothSticksHeld = (held & HidNpadButton_StickL) && (held & HidNpadButton_StickR);
        if (bothSticksHeld && !screenToggleLatched) {
            screenToggleLatched = true;
            if (screenOn) {
                lblSwitchBacklightOff(0);
            } else {
                lblSwitchBacklightOn(0);
            }
            screenOn = !screenOn;
        } else if (!bothSticksHeld) {
            screenToggleLatched = false;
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
    appletUnhook(&appletHookCookie);
    lblSwitchBacklightOn(0); // never leave the console dark on the way out
    lblExit();
    close(sock);
    socketExit();
    consoleExit(NULL);
    return 0;
}
