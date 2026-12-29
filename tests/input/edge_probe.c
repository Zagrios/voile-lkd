/* Read-only Windows check for USB Edge. Only the isolated protocol fixture
 * accepts a test output packet, never a physical controller.
 * x86_64-w64-mingw32-gcc -Wall -Wextra -Werror -O2 edge_probe.c -o edge_probe.exe -lhid -lsetupapi -lxinput
 */
#include <windows.h>
#include <setupapi.h>
#include <hidsdi.h>
#include <hidclass.h>
#include <hidusage.h>
#include <xinput.h>
#include <stdio.h>
#include <string.h>

enum mode { PROBE, ABSENT, WATCH, FIXTURE };
static USHORT expected_pid = 0x0df2;
enum { INPUT_SIZE = 64, DISCOVERY_MS = 5500, SAMPLE_MS = 2500, WATCH_MS = 30000 };

static BOOL no_xinput(void)
{
    BOOL clear = TRUE;
    for (DWORD i = 0; i < XUSER_MAX_COUNT; ++i)
    {
        XINPUT_STATE state;
        DWORD rc = XInputGetState(i, &state);
        if (rc == ERROR_DEVICE_NOT_CONNECTED) continue;
        if (rc == ERROR_SUCCESS) printf("Unexpected XInput controller in slot %lu\n", i);
        else printf("XInput slot %lu query failed (%lu)\n", i, rc);
        clear = FALSE;
    }
    return clear;
}

/* Get metadata without requesting input access to unrelated devices. An
 * incomplete enumeration cannot establish either uniqueness or absence. */
static int find_edge(WCHAR path[MAX_PATH])
{
    GUID guid;
    HidD_GetHidGuid(&guid);
    HDEVINFO set = SetupDiGetClassDevsW(&guid, NULL, NULL, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
    if (set == INVALID_HANDLE_VALUE) return -1;

    int found = 0;
    SP_DEVICE_INTERFACE_DATA iface = { .cbSize = sizeof(iface) };
    for (DWORD i = 0; ; ++i)
    {
        union {
            SP_DEVICE_INTERFACE_DETAIL_DATA_W detail;
            BYTE bytes[sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W) + MAX_PATH * sizeof(WCHAR)];
        } info;
        info.detail.cbSize = sizeof(info.detail);
        if (!SetupDiEnumDeviceInterfaces(set, NULL, &guid, i, &iface))
        {
            if (GetLastError() != ERROR_NO_MORE_ITEMS) goto error;
            break;
        }
        if (!SetupDiGetDeviceInterfaceDetailW(set, &iface, &info.detail, sizeof(info), NULL, NULL))
            goto error;
        HANDLE h = CreateFileW(info.detail.DevicePath, 0, FILE_SHARE_READ | FILE_SHARE_WRITE,
                               NULL, OPEN_EXISTING, 0, NULL);
        if (h == INVALID_HANDLE_VALUE) goto error;
        HIDD_ATTRIBUTES attr = { .Size = sizeof(attr) };
        BOOL ok = HidD_GetAttributes(h, &attr);
        CloseHandle(h);
        if (!ok) goto error;
        if (attr.VendorID != 0x054c || (attr.ProductID != 0x0df2 && attr.ProductID != 0x0ce6)) continue;
        if (attr.ProductID != expected_pid)
        {
            printf("Unexpected Sony 054c:%04x, expected 054c:%04x\n", attr.ProductID, expected_pid);
            SetupDiDestroyDeviceInfoList(set);
            return -1;
        }
        if (wcslen(info.detail.DevicePath) >= MAX_PATH) goto error;
        wcscpy(path, info.detail.DevicePath);
        ++found;
    }
    SetupDiDestroyDeviceInfoList(set);
    return found;
error:
    printf("HID scan incomplete (%lu)\n", GetLastError());
    SetupDiDestroyDeviceInfoList(set);
    return -1;
}

/* Same request as HidD_GetFeature, retaining the actual transfer length.
 * Do not print the payload, serial number or device path. */
static void feature(HANDLE h, BYTE id, DWORD expected)
{
    BYTE data[64] = {id};
    DWORD length = 0;
    if (!DeviceIoControl(h, IOCTL_HID_GET_FEATURE, NULL, 0, data, expected, &length, NULL))
    {
        printf("Feature %02x unavailable (%lu)\n", id, GetLastError());
        return;
    }
    BOOL nonzero = FALSE;
    for (DWORD i = 1; i < expected; ++i) nonzero |= data[i] != 0;
    printf("Feature %02x bytes=%lu %s\n", id, length,
           length == expected && data[0] == id && nonzero ? "OK" : "invalid");
}

static BOOL sample(HANDLE h, enum mode mode)
{
    BOOL watch = mode == WATCH, echoed = FALSE;
    PHIDP_PREPARSED_DATA pp;
    HIDP_CAPS caps;
    if (!HidD_GetPreparsedData(h, &pp)) return FALSE;
    NTSTATUS rc = HidP_GetCaps(pp, &caps);
    HidD_FreePreparsedData(pp);
    if (rc != HIDP_STATUS_SUCCESS) return FALSE;
    printf("054c:%04x usage=%04x:%04x input=%u output=%u feature=%u\n",
           expected_pid, caps.UsagePage, caps.Usage, caps.InputReportByteLength,
           caps.OutputReportByteLength, caps.FeatureReportByteLength);
    if (caps.UsagePage != HID_USAGE_PAGE_GENERIC || caps.Usage != HID_USAGE_GENERIC_GAMEPAD ||
        caps.InputReportByteLength != INPUT_SIZE) return FALSE;
    feature(h, 0x05, 41);
    feature(h, 0x20, 64);
    if (mode == FIXTURE)
    {
        /* Wine normalizes the Edge product name. Only the test endpoint
         * includes this marker in its synthetic firmware report. */
        BYTE marker[64] = {0x20};
        BYTE output[64] = {2};
        if (!HidD_GetFeature(h, marker, sizeof(marker)) ||
            memcmp(marker + 1, "rl-mac-test-only", sizeof("rl-mac-test-only")))
        {
            puts("Test endpoint not detected, refusing output");
            return FALSE;
        }
        output[63] = 0x57;
        if (!HidD_SetOutputReport(h, output, sizeof(output)))
        {
            printf("Test output failed (%lu)\n", GetLastError());
            return FALSE;
        }
    }

    /* Observe at least one 2 s Wine XInput refresh. Report byte 7 advances
     * even at rest. Dropped reports and counter wrap are both possible. */
    DWORD start = GetTickCount(), last_poll = start, last_print = start;
    DWORD count = 0, changes = 0, changed_at = start;
    BYTE previous[INPUT_SIZE] = {0};
    if (watch) puts("Move sticks, pull triggers and press buttons for 30 seconds.");
    do
    {
        BYTE data[INPUT_SIZE];
        DWORD length;
        if (!ReadFile(h, data, sizeof(data), &length, NULL))
        {
            printf("HID read failed (%lu)\n", GetLastError());
            return FALSE;
        }
        if (length != INPUT_SIZE || data[0] != 1)
        {
            printf("Unexpected input length=%lu id=%02x\n", length, length ? data[0] : 0);
            return FALSE;
        }
        if (mode == FIXTURE && data[63] == 0x57) echoed = TRUE;
        DWORD now = GetTickCount();
        if (count && data[7] != previous[7])
        {
            ++changes;
            changed_at = now;
        }
        if (watch && (!count || now - last_print >= 100 || memcmp(data + 8, previous + 8, 3)))
        {
            printf("LX=%3u LY=%3u RX=%3u RY=%3u L2=%3u R2=%3u buttons=%02x %02x %02x\n",
                   data[1], data[2], data[3], data[4], data[5], data[6], data[8], data[9], data[10]);
            last_print = now;
        }
        memcpy(previous, data, sizeof(data));
        ++count;
        if (now - last_poll >= 200)
        {
            if (!no_xinput()) return FALSE;
            last_poll = now;
        }
    } while (GetTickCount() - start < (watch ? WATCH_MS : SAMPLE_MS));
    printf("USB input id=01 bytes=64 reports=%lu sequence_changes=%lu\n", count, changes);
    if (mode == FIXTURE && !echoed) return FALSE;
    return changes >= 2 && GetTickCount() - changed_at < 1000;
}

static DWORD WINAPI run(void *arg)
{
    enum mode mode = *(enum mode *)arg;
    WCHAR path[MAX_PATH], final_path[MAX_PATH];
    DWORD start = GetTickCount();
    for (;;)
    {
        if (!no_xinput()) return 1;
        int found = find_edge(path);
        if (found < 0) return 1;
        if (found)
        {
            printf("HID 054c:%04x count=%d\n", expected_pid, found);
            if (mode == ABSENT || found != 1) return 1;
            break;
        }
        if (GetTickCount() - start >= DISCOVERY_MS)
        {
            printf("HID 054c:%04x count=0\n", expected_pid);
            return mode == ABSENT ? 0 : 1;
        }
        Sleep(200);
    }
    DWORD access = mode == FIXTURE ? GENERIC_READ | GENERIC_WRITE : GENERIC_READ;
    HANDLE h = CreateFileW(path, access, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           NULL, OPEN_EXISTING, 0, NULL);
    if (h == INVALID_HANDLE_VALUE)
    {
        printf("HID open failed (%lu)\n", GetLastError());
        return 1;
    }
    BOOL ok = sample(h, mode);
    CloseHandle(h);
    if (!ok || !no_xinput()) return 1;
    if (find_edge(final_path) != 1 || wcscmp(path, final_path))
    {
        puts("HID device list changed");
        return 1;
    }
    return 0;
}

int main(int argc, char **argv)
{
    enum mode mode = PROBE;
    if (argc > 1 && !strcmp(argv[1], "--dualsense"))
    {
        expected_pid = 0x0ce6;
        ++argv;
        --argc;
    }
    if (argc == 2 && !strcmp(argv[1], "--absent")) mode = ABSENT;
    else if (argc == 2 && !strcmp(argv[1], "--fixture")) mode = FIXTURE;
    else if (argc == 2 && !strcmp(argv[1], "--watch")) mode = WATCH;
    else if (argc != 1)
    {
        puts("Usage: edge_probe.exe [--dualsense] [--absent | --watch | --fixture]");
        return 2;
    }
    setvbuf(stdout, NULL, _IONBF, 0);
    /* Bound even synchronous HID queries and the first XInput startup. */
    HANDLE worker = CreateThread(NULL, 0, run, &mode, 0, NULL);
    if (!worker) return 1;
    DWORD timeout = DISCOVERY_MS + (mode == WATCH ? WATCH_MS : SAMPLE_MS) + 1000;
    DWORD result;
    if (WaitForSingleObject(worker, timeout) != WAIT_OBJECT_0 || !GetExitCodeThread(worker, &result))
    {
        CancelSynchronousIo(worker);
        puts("FAIL: device query or input timed out");
        ExitProcess(1);
    }
    CloseHandle(worker);
    puts(result ? "FAIL" : "PASS: XInput slots 0-3 disconnected");
    return result;
}
