#include <common.h>
#include <libcd.h>
#include <libapi.h>
#include "libcd_stream.h"

void StUnSetRing() {
    EnterCriticalSection();
#ifndef __psyz
    if (DS_active == 1) {
        DsDataCallback(NULL);
        DsReadyCallback(NULL);
    } else {
#endif
        CdDataCallback(NULL);
        CdReadyCallback(NULL);
#ifndef __psyz
    }
    *D_800B5410 = 0;
    *D_800B541C = 0;
#else
    /* The PS1 clears the ring address and size here. Without it the host
     * stream interrupt keeps writing sectors of a closed movie into memory the
     * game has reused (Resident Evil 2's first room background). */
    StRingAddr = NULL;
    StRingSize = 0;
#endif
    ExitCriticalSection();
}
