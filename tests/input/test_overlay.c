#include <assert.h>
#include "edge_overlay.h"

int main(void)
{
    uint8_t raw[64] = {1, 255, 34, 145, 143, 234, 42, 96, 0x21, 255, 255, 255};
    uint8_t shown[64];
    memset(raw + 33, 0x55, 8);
    edge_visible_report(shown, raw, false);
    assert(!memcmp(shown, raw, sizeof(raw)));
    for (int press = 0; press < 2; press++) {
        raw[8] = press ? 0x81 : 0x21;
        raw[7]++;
        edge_visible_report(shown, raw, true);
        assert(shown[0] == 1 && shown[7] == raw[7] && shown[8] == 8);
        for (int i = 1; i <= 4; ++i) assert(shown[i] == 128);
        assert(!shown[5] && !shown[6] && !shown[9] && !shown[10] && !shown[11]);
        for (int i = 33; i <= 37; i += 4)
            assert(shown[i] == 0x80 && !shown[i + 1] && !shown[i + 2] && !shown[i + 3]);
    }
    edge_visible_report(shown, raw, false);
    assert(shown[8] == 0x81 && !memcmp(shown, raw, sizeof(raw)));
}
