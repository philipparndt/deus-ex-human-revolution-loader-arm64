// steam.dll: the Steam2 API used by the DRM wrapper of older Steam releases
// (e.g. Deus Ex GOTY's DeusEx.exe). The wrapper checks that the account owns
// the game; the games are only downloaded through Steam by their owners, so
// the checks succeed offline. All functions are cdecl (STEAM_CALL).
#include "win.h"

#include <string.h>

// TSteamError: eSteamError, eDetailedErrorType, nDetailedErrorCode, szDesc[255]
static void no_error(gaddr_t err) {
    if (err) memset(g2h(err), 0, 12 + 255);
}

// int SteamStartup(unsigned int usingMask, TSteamError *err)
WAPI_C(steam, SteamStartup) {
    LOGI("steam: SteamStartup(%#x)", ARG(0));
    no_error(ARG(1));
    RET(1);
}

// int SteamCleanup(TSteamError *err)
WAPI_C(steam, SteamCleanup) {
    no_error(ARG(0));
    RET(1);
}

// int SteamIsAppSubscribed(unsigned appId, int *subscribed, int *pending, TSteamError *err)
WAPI_C(steam, SteamIsAppSubscribed) {
    LOGI("steam: SteamIsAppSubscribed(%u)", ARG(0));
    if (ARG(1)) gwrite32(ARG(1), 1);
    if (ARG(2)) gwrite32(ARG(2), 0);
    no_error(ARG(3));
    RET(1);
}
