/* Native USB endpoint for the Obelisk input bus. The HID device
 * and all nonblocking sockets share the main run loop. No SDL mapping. */
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/hid/IOHIDLib.h>
#include <errno.h>
#include <fcntl.h>
#include <notify.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include "obelisk_input_protocol.h"
#include "edge_host.h"
#include "edge_wire.h"
#include "edge_overlay.h"

#define LOG(...) do { fprintf(stderr, "edge-host: " __VA_ARGS__); fputc('\n', stderr); } while (0)

struct client {
    CFFileDescriptorRef socket;
    bool ready;
    size_t received, pending;
    uint8_t in[sizeof(struct si_hdr) + SI_MAX_PAYLOAD], out[65536];
};

static struct client clients[8];
static IOHIDDeviceRef pad;
static uint32_t last_id;
static uint32_t added_type;
static struct edge_added added;
static uint8_t input_buffer[sizeof(((struct edge_packet *)0)->data)];
static volatile sig_atomic_t stopping;
static int overlay_token = NOTIFY_TOKEN_INVALID;

/* Use Obelisk's own overlay state. A stale notification from a dead
 * launcher must not mute the controller. */
static bool overlay_open(void)
{
    uint64_t state;
    if (overlay_token == NOTIFY_TOKEN_INVALID ||
        notify_get_state(overlay_token, &state) != NOTIFY_STATUS_OK || !(uint32_t)state)
        return false;
    pid_t owner = (pid_t)(state >> 32);
    return owner > 0 && (kill(owner, 0) == 0 || errno == EPERM);
}

static void stop(int sig) { stopping = sig; }

static void dispose(CFFileDescriptorRef fd)
{
    CFFileDescriptorInvalidate(fd);
    CFRelease(fd);
}

static CFFileDescriptorRef watch(int fd, CFFileDescriptorCallBack callback, void *context)
{
    CFFileDescriptorContext ctx = {.info = context};
    if (fcntl(fd, F_SETFL, O_NONBLOCK) == -1) { close(fd); return NULL; }
    CFFileDescriptorRef ref = CFFileDescriptorCreate(NULL, fd, true, callback, &ctx);
    if (!ref) { close(fd); return NULL; }
    CFRunLoopSourceRef source = CFFileDescriptorCreateRunLoopSource(NULL, ref, 0);
    if (!source) { dispose(ref); return NULL; }
    CFRunLoopAddSource(CFRunLoopGetCurrent(), source, kCFRunLoopDefaultMode);
    CFRelease(source);
    CFFileDescriptorEnableCallBacks(ref, kCFFileDescriptorReadCallBack);
    return ref;
}

static void disconnect(struct client *c)
{
    dispose(c->socket);
    c->socket = NULL;
    c->ready = false;
    c->received = c->pending = 0;
}

static void flush(struct client *c)
{
    ssize_t n = write(CFFileDescriptorGetNativeDescriptor(c->socket), c->out, c->pending);
    if (n > 0) {
        c->pending -= n;
        if (c->pending) memmove(c->out, c->out + n, c->pending);
    } else if (!n || (errno != EAGAIN && errno != EINTR)) {
        disconnect(c);
        return;
    }
    if (c->pending) CFFileDescriptorEnableCallBacks(c->socket, kCFFileDescriptorWriteCallBack);
}

static void event(struct client *c, uint32_t type, const void *data, uint32_t size)
{
    struct si_hdr header = {type, size};
    if (sizeof(header) + size > sizeof(c->out) - c->pending) {
        LOG("disconnecting slow reader");
        disconnect(c);
        return;
    }
    size_t start = c->pending;
    memcpy(c->out + start, &header, sizeof(header));
    memcpy(c->out + start + sizeof(header), data, size);
    c->pending += sizeof(header) + size;
    if (!start) flush(c);
}

static void broadcast(uint32_t type, const void *data, uint32_t size)
{
    for (size_t i = 0; i < sizeof(clients) / sizeof(*clients); ++i)
        if (clients[i].ready) event(&clients[i], type, data, size);
}

static void handle(struct client *c, struct si_hdr h, const uint8_t *data)
{
    if (!c->ready) {
        struct si_hello hello;
        if (h.type != SI_HELLO || h.len != sizeof(hello)) { disconnect(c); return; }
        memcpy(&hello, data, sizeof(hello));
        if (hello.version != SI_PROTOCOL_VERSION) { disconnect(c); return; }
        hello.pid = getpid();
        c->ready = true;
        event(c, SI_EV_HELLO, &hello, sizeof(hello));
        if (c->ready && pad) event(c, added_type, &added, sizeof(added));
    } else if (h.type == EDGE_OUTPUT && h.len == sizeof(struct edge_packet) && pad) {
        struct edge_packet p;
        memcpy(&p, data, sizeof(p));
        if (p.gamepad_id != added.device.gamepad_id || p.data[0] != 0x02) return;
        IOReturn result = IOHIDDeviceSetReport(pad, kIOHIDReportTypeOutput, 0x02, p.data, sizeof(p.data));
        static uint32_t logged_id;
        static IOReturn previous;
        if (logged_id != p.gamepad_id || previous != result) {
            LOG("USB output 02: IOReturn 0x%x", result);
            logged_id = p.gamepad_id;
            previous = result;
        }
    }
}

static void client_io(CFFileDescriptorRef fd, CFOptionFlags flags, void *context)
{
    struct client *c = context;
    if ((flags & kCFFileDescriptorWriteCallBack) && c->pending) flush(c);
    if (!c->socket || !(flags & kCFFileDescriptorReadCallBack)) return;
    ssize_t n = read(CFFileDescriptorGetNativeDescriptor(fd), c->in + c->received,
                     sizeof(c->in) - c->received);
    if (n > 0) c->received += n;
    else if (!n || (errno != EAGAIN && errno != EINTR)) { disconnect(c); return; }
    size_t offset = 0;
    while (c->received - offset >= sizeof(struct si_hdr)) {
        struct si_hdr h;
        memcpy(&h, c->in + offset, sizeof(h));
        if (h.len > SI_MAX_PAYLOAD) { disconnect(c); return; }
        if (sizeof(h) + h.len > c->received - offset) break;
        handle(c, h, c->in + offset + sizeof(h));
        if (!c->socket) return;
        offset += sizeof(h) + h.len;
    }
    c->received -= offset;
    if (offset && c->received) memmove(c->in, c->in + offset, c->received);
    CFFileDescriptorEnableCallBacks(fd, kCFFileDescriptorReadCallBack);
}

static void accept_client(CFFileDescriptorRef listener, CFOptionFlags flags, void *context)
{
    (void)flags;
    (void)context;
    int fd = accept(CFFileDescriptorGetNativeDescriptor(listener), NULL, NULL);
    CFFileDescriptorEnableCallBacks(listener, kCFFileDescriptorReadCallBack);
    if (fd < 0) return;
    uid_t uid;
    gid_t gid;
    if (!getpeereid(fd, &uid, &gid) && uid == getuid()) {
        for (size_t i = 0; i < sizeof(clients) / sizeof(*clients); ++i) {
            if (clients[i].socket) continue;
            clients[i].socket = watch(fd, client_io, &clients[i]);
            return;
        }
    }
    close(fd);
}

static CFFileDescriptorRef listen_local(const char *dir, struct sockaddr_un *addr)
{
    struct stat st;
    if ((mkdir(dir, 0700) && errno != EEXIST) || lstat(dir, &st) || !S_ISDIR(st.st_mode)
        || st.st_uid != getuid() || (st.st_mode & 0077)) {
        LOG("expected a private directory owned by this user");
        return NULL;
    }
    int n = snprintf(addr->sun_path, sizeof(addr->sun_path), "%s/input.sock", dir);
    if (n < 0 || (size_t)n >= sizeof(addr->sun_path)) { LOG("socket path too long"); return NULL; }
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0 || bind(fd, (struct sockaddr *)addr, sizeof(*addr))) {
        LOG("cannot bind input.sock: %s", strerror(errno));
        if (fd >= 0) close(fd);
        return NULL;
    }
    CFFileDescriptorRef listener = NULL;
    if (chmod(addr->sun_path, 0600) || listen(fd, 8)) close(fd);
    else listener = watch(fd, accept_client, NULL);
    if (!listener) { LOG("cannot listen on input.sock"); unlink(addr->sun_path); }
    return listener;
}

static void input(void *context, IOReturn status, void *sender, IOHIDReportType type,
                  uint32_t id, uint8_t *bytes, CFIndex size)
{
    (void)sender;
    struct edge_packet p;
    if (!pad || context != pad || status != kIOReturnSuccess || type != kIOHIDReportTypeInput
        || id != 0x01 || size != sizeof(p.data) || bytes[0] != id) return;
    p.gamepad_id = added.device.gamepad_id;
    edge_visible_report(p.data, bytes, overlay_open());
    broadcast(EDGE_INPUT, &p, sizeof(p));
}

static int number(IOHIDDeviceRef device, CFStringRef key)
{
    CFNumberRef value = IOHIDDeviceGetProperty(device, key);
    int n;
    return value && CFGetTypeID(value) == CFNumberGetTypeID() &&
           CFNumberGetValue(value, kCFNumberIntType, &n) ? n : 0;
}

static void feature(uint8_t id, uint8_t *data, CFIndex size)
{
    CFIndex length = size;
    if (IOHIDDeviceGetReport(pad, kIOHIDReportTypeFeature, id, data, &length) != kIOReturnSuccess
        || length != size || data[0] != id) memset(data, 0, size);
}

static void attach(void *context, IOReturn status, void *sender, IOHIDDeviceRef device)
{
    (void)context;
    (void)sender;
    if (status != kIOReturnSuccess || pad || last_id == UINT32_MAX) return;
    CFStringRef transport = IOHIDDeviceGetProperty(device, CFSTR(kIOHIDTransportKey));
    if (!transport || !CFEqual(transport, CFSTR(kIOHIDTransportUSBValue))
        || number(device, CFSTR(kIOHIDVendorIDKey)) != EDGE_VENDOR
        || number(device, CFSTR(kIOHIDProductIDKey)) != EDGE_PRODUCT
        || !IOHIDDeviceConformsTo(device, kHIDPage_GenericDesktop, kHIDUsage_GD_GamePad)) return;
    CFDataRef desc = IOHIDDeviceGetProperty(device, CFSTR(kIOHIDReportDescriptorKey));
    if (!desc || CFGetTypeID(desc) != CFDataGetTypeID() || CFDataGetLength(desc) <= 0
        || CFDataGetLength(desc) > (CFIndex)sizeof(added.descriptor)
        || number(device, CFSTR(kIOHIDMaxInputReportSizeKey)) != sizeof(input_buffer)) {
        LOG("unsupported USB HID descriptor or input length");
        return;
    }
    status = IOHIDDeviceOpen(device, kIOHIDOptionsTypeNone);
    if (status != kIOReturnSuccess) { LOG("cannot open USB Edge: 0x%x", status); return; }
    pad = device;
    CFRetain(pad);
    memset(&added, 0, sizeof(added));
    added.device.gamepad_id = ++last_id;
    added.device.vendor = EDGE_VENDOR;
    added.device.product = EDGE_PRODUCT;
    added.device.version = number(pad, CFSTR(kIOHIDVersionNumberKey));
    added.device.bus = SI_BUS_USB;
    CFStringRef name = IOHIDDeviceGetProperty(pad, CFSTR(kIOHIDProductKey));
    if (!name || CFGetTypeID(name) != CFStringGetTypeID() ||
        !CFStringGetCString(name, added.device.name, sizeof(added.device.name), kCFStringEncodingUTF8))
        snprintf(added.device.name, sizeof(added.device.name), "DualSense Edge Wireless Controller");
    added.size = CFDataGetLength(desc);
    memcpy(added.descriptor, CFDataGetBytePtr(desc), added.size);
    feature(0x05, added.calibration, sizeof(added.calibration));
    feature(0x09, added.pairing, sizeof(added.pairing));
    feature(0x20, added.firmware, sizeof(added.firmware));
    LOG("USB 054c:0df2 descriptor=%u features: %s %s %s", added.size,
        added.calibration[0] ? "05" : "--", added.pairing[0] ? "09" : "--", added.firmware[0] ? "20" : "--");
    broadcast(added_type, &added, sizeof(added));
    IOHIDDeviceRegisterInputReportCallback(pad, input_buffer, sizeof(input_buffer), input, pad);
    IOHIDDeviceScheduleWithRunLoop(pad, CFRunLoopGetCurrent(), kCFRunLoopDefaultMode);
}

static void detach(void *context, IOReturn status, void *sender, IOHIDDeviceRef device)
{
    (void)context;
    (void)status;
    (void)sender;
    if (!pad || pad != device) return;
    pad = NULL;
    IOHIDDeviceRegisterInputReportCallback(device, input_buffer, sizeof(input_buffer), NULL, NULL);
    IOHIDDeviceUnscheduleFromRunLoop(device, CFRunLoopGetCurrent(), kCFRunLoopDefaultMode);
    IOHIDDeviceClose(device, kIOHIDOptionsTypeNone);
    CFRelease(device);
    struct si_gamepad removed = {added.device.gamepad_id};
    broadcast(SI_EV_REMOVED, &removed, sizeof(removed));
    memset(&added, 0, sizeof(added));
    LOG("USB Edge detached");
}

static IOHIDManagerRef monitor_edges(void)
{
    /* The manager discovers matching devices. Only attach() may open one. */
    IOHIDManagerRef manager = IOHIDManagerCreate(NULL, kIOHIDManagerOptionIndependentDevices);
    if (!manager) return NULL;
    int vendor = EDGE_VENDOR, product = EDGE_PRODUCT;
    CFNumberRef vid = CFNumberCreate(NULL, kCFNumberIntType, &vendor);
    CFNumberRef pid = CFNumberCreate(NULL, kCFNumberIntType, &product);
    const void *keys[] = {CFSTR(kIOHIDVendorIDKey), CFSTR(kIOHIDProductIDKey), CFSTR(kIOHIDTransportKey)};
    const void *values[] = {vid, pid, CFSTR(kIOHIDTransportUSBValue)};
    CFDictionaryRef match = CFDictionaryCreate(NULL, keys, values, 3,
                                               &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CFRelease(vid);
    CFRelease(pid);
    if (!match) { CFRelease(manager); return NULL; }
    IOHIDManagerSetDeviceMatching(manager, match);
    CFRelease(match);
    IOHIDManagerRegisterDeviceMatchingCallback(manager, attach, NULL);
    IOHIDManagerRegisterDeviceRemovalCallback(manager, detach, NULL);
    IOHIDManagerScheduleWithRunLoop(manager, CFRunLoopGetCurrent(), kCFRunLoopDefaultMode);
    return manager;
}

int edge_host_run(const char *dir, bool as_dualsense)
{
    added_type = as_dualsense ? EDGE_ADDED_DUALSENSE : EDGE_ADDED;
    pid_t parent = getppid();
    signal(SIGTERM, stop);
    signal(SIGHUP, stop);
    signal(SIGINT, stop);
    signal(SIGPIPE, SIG_IGN);
    umask(0077);
    struct sockaddr_un address = {.sun_family = AF_UNIX};
    CFFileDescriptorRef listener = listen_local(dir, &address);
    if (!listener) return 1;
    IOHIDManagerRef manager = monitor_edges();
    if (manager) {
        if (notify_register_check("com.zagrios.obelisk.overlay", &overlay_token) != NOTIFY_STATUS_OK) {
            LOG("cannot subscribe to the Obelisk overlay");
            overlay_token = NOTIFY_TOKEN_INVALID;
        }
        LOG("listening for Wine on input.sock and USB Edge 054c:0df2 (mode %s)",
            as_dualsense ? "dualsense" : "usb-edge");
        while (!stopping && parent > 1 && parent == getppid())
            CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.05, false);
        IOHIDManagerUnscheduleFromRunLoop(manager, CFRunLoopGetCurrent(), kCFRunLoopDefaultMode);
        detach(NULL, kIOReturnSuccess, NULL, pad);
        if (overlay_token != NOTIFY_TOKEN_INVALID) notify_cancel(overlay_token);
        CFRelease(manager);
    } else LOG("cannot monitor USB devices");
    for (size_t i = 0; i < sizeof(clients) / sizeof(*clients); ++i)
        if (clients[i].socket) disconnect(&clients[i]);
    dispose(listener);
    unlink(address.sun_path);
    return manager ? 0 : 1;
}
