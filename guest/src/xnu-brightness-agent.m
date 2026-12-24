/*
 * xnu-brightness-agent.m — macOS guest bidirectional screen brightness bridge.
 *
 * Watches XnuHIDDevice ("xnulinux Display Backlight", UsagePage 0x80 / 0x01)
 * for brightness changes written by CoreBrightness/BCHIDBrtControl (Control Center
 * or System Settings slider), forwards normalized 0..10000 levels over UDP (XBR1)
 * to host xnu-brightnessd, and applies host KDE brightness changes back to macOS
 * via DisplayServicesSetBrightness() so both sliders stay 1:1 in sync.
 *
 * Build on macOS guest:
 *   clang -O2 -Wall -Wextra -fobjc-arc -framework Foundation -framework IOKit \
 *     -framework CoreGraphics xnu-brightness-agent.m -o /usr/local/bin/xnu-brightness-agent
 */

#import <Foundation/Foundation.h>
#import <CoreGraphics/CoreGraphics.h>
#import <IOKit/IOKitLib.h>
#import <IOKit/IOMessage.h>
#import <arpa/inet.h>
#import <dlfcn.h>
#import <math.h>
#import <netinet/in.h>
#import <stdint.h>
#import <stdio.h>
#import <stdlib.h>
#import <string.h>
#import <sys/socket.h>
#import <time.h>
#import <unistd.h>

#define XBR_MAGIC      "XBR1"
#define XBR_TYPE_HELLO 1u
#define XBR_TYPE_SET   2u

struct __attribute__((packed)) xbr_pkt {
    char     magic[4];
    uint8_t  type;
    uint8_t  flags;
    uint16_t level;   /* 0 .. 10000 (0.00% .. 100.00%) */
    uint32_t seq;
};

typedef bool (*ds_can_change_fn)(CGDirectDisplayID);
typedef int  (*ds_get_brt_fn)(CGDirectDisplayID, float *);
typedef int  (*ds_set_brt_fn)(CGDirectDisplayID, float);

static ds_can_change_fn p_can_change;
static ds_get_brt_fn    p_get_brt;
static ds_set_brt_fn    p_set_brt;

static int                g_sock = -1;
static struct sockaddr_in g_host_addr;
static uint32_t           g_tx_seq = 0;

static io_service_t       g_hid_svc = IO_OBJECT_NULL;
static io_object_t        g_interest_notif = IO_OBJECT_NULL;
static IONotificationPortRef g_notify_port = NULL;
static uint64_t           g_last_seq = 0;

/* Loop prevention & boot startup guard */
static uint64_t           g_boot_ms = 0;
static int                g_host_synced = 0;
static uint64_t           g_last_host_apply_ms = 0;
static int                g_last_host_level = -1;
static int                g_last_sent_level = -1;

static uint64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
}

static void send_pkt(uint8_t type, uint16_t level)
{
    if (g_sock < 0)
        return;
    struct xbr_pkt pkt;
    memcpy(pkt.magic, XBR_MAGIC, 4);
    pkt.type = type;
    pkt.flags = 0;
    pkt.level = level;
    pkt.seq = ++g_tx_seq;
    sendto(g_sock, &pkt, sizeof(pkt), 0, (const struct sockaddr *)&g_host_addr, sizeof(g_host_addr));
}

static int read_guest_level(void)
{
    CGDirectDisplayID did = CGMainDisplayID();
    if (p_get_brt) {
        float v = -1.0f;
        if (p_get_brt(did, &v) == 0 && v >= 0.0f && v <= 1.05f) {
            if (v < 0.0f) v = 0.0f;
            if (v > 1.0f) v = 1.0f;
            return (int)lroundf(v * 10000.0f);
        }
    }
    /* Fallback to raw HID BacklightNits (400..50000) if DisplayServices isn't ready yet */
    if (g_hid_svc != IO_OBJECT_NULL) {
        CFTypeRef ref = IORegistryEntryCreateCFProperty(g_hid_svc, CFSTR("BacklightNits"), kCFAllocatorDefault, 0);
        if (ref && CFGetTypeID(ref) == CFNumberGetTypeID()) {
            uint32_t nits = 22720;
            CFNumberGetValue((CFNumberRef)ref, kCFNumberSInt32Type, &nits);
            CFRelease(ref);
            if (nits < 400) nits = 400;
            if (nits > 50000) nits = 50000;
            return (int)lround(((double)(nits - 400) / (50000.0 - 400.0)) * 10000.0);
        }
        if (ref) CFRelease(ref);
    }
    return -1;
}

static void apply_host_level(uint16_t level)
{
    if (level > 10000)
        level = 10000;
    g_host_synced = 1;
    g_last_host_level = (int)level;
    g_last_host_apply_ms = now_ms();
    g_last_sent_level = (int)level;

    CGDirectDisplayID did = CGMainDisplayID();
    if (p_set_brt && (!p_can_change || p_can_change(did))) {
        float f = (float)level / 10000.0f;
        int rc = p_set_brt(did, f);
        if (rc != 0)
            fprintf(stderr, "xnu-brightness-agent: DisplayServicesSetBrightness(%.4f) rc=%d\n", f, rc);
    }
}

static void handle_hid_property_change(void)
{
    if (g_hid_svc == IO_OBJECT_NULL)
        return;
    CFTypeRef seqRef = IORegistryEntryCreateCFProperty(g_hid_svc, CFSTR("BacklightSeq"), kCFAllocatorDefault, 0);
    uint64_t seq = g_last_seq;
    if (seqRef && CFGetTypeID(seqRef) == CFNumberGetTypeID())
        CFNumberGetValue((CFNumberRef)seqRef, kCFNumberSInt64Type, &seq);
    if (seqRef)
        CFRelease(seqRef);
    if (seq == g_last_seq)
        return;
    g_last_seq = seq;

    uint64_t now = now_ms();
    /* Ignore CoreBrightness boot restore during first 2.5s before host syncs */
    if (!g_host_synced && (now - g_boot_ms) < 2500ULL)
        return;

    int lvl = read_guest_level();
    if (lvl < 0)
        return;

    /* Suppress echo caused by our own DisplayServicesSetBrightness() call */
    if (g_last_host_level >= 0 && (now - g_last_host_apply_ms) < 500ULL &&
        abs(lvl - g_last_host_level) <= 80) {
        return;
    }
    if (lvl == g_last_sent_level)
        return;
    g_last_sent_level = lvl;
    send_pkt(XBR_TYPE_SET, (uint16_t)lvl);
}

static void on_hid_interest(void *refcon, io_service_t service, natural_t msgType, void *msgArg)
{
    (void)refcon; (void)service; (void)msgArg;
    if (msgType == kIOMessageServicePropertyChange)
        handle_hid_property_change();
}

static int attach_backlight_hid(dispatch_queue_t q)
{
    if (g_hid_svc != IO_OBJECT_NULL)
        return 0;
    CFMutableDictionaryRef match = IOServiceMatching("XnuHIDDevice");
    if (!match)
        return -1;
    io_iterator_t it = IO_OBJECT_NULL;
    if (IOServiceGetMatchingServices(kIOMainPortDefault, match, &it) != KERN_SUCCESS)
        return -1;

    io_service_t svc;
    while ((svc = IOIteratorNext(it)) != IO_OBJECT_NULL) {
        CFTypeRef prod = IORegistryEntryCreateCFProperty(svc, CFSTR("Product"), kCFAllocatorDefault, 0);
        bool ok = (prod && CFGetTypeID(prod) == CFStringGetTypeID() &&
                   CFStringCompare((CFStringRef)prod, CFSTR("xnulinux Display Backlight"), 0) == kCFCompareEqualTo);
        if (prod) CFRelease(prod);
        if (ok) {
            g_hid_svc = svc;
            break;
        }
        IOObjectRelease(svc);
    }
    IOObjectRelease(it);
    if (g_hid_svc == IO_OBJECT_NULL)
        return -1;

    /* Snapshot initial BacklightSeq so boot-time setReport isn't echoed to host */
    CFTypeRef seqRef = IORegistryEntryCreateCFProperty(g_hid_svc, CFSTR("BacklightSeq"), kCFAllocatorDefault, 0);
    if (seqRef && CFGetTypeID(seqRef) == CFNumberGetTypeID())
        CFNumberGetValue((CFNumberRef)seqRef, kCFNumberSInt64Type, &g_last_seq);
    if (seqRef)
        CFRelease(seqRef);

    g_notify_port = IONotificationPortCreate(kIOMainPortDefault);
    IONotificationPortSetDispatchQueue(g_notify_port, q);
    kern_return_t kr = IOServiceAddInterestNotification(
        g_notify_port, g_hid_svc, kIOGeneralInterest, on_hid_interest, NULL, &g_interest_notif);
    if (kr != KERN_SUCCESS) {
        fprintf(stderr, "xnu-brightness-agent: IOServiceAddInterestNotification failed: 0x%x\n", kr);
        return -1;
    }
    fprintf(stderr, "xnu-brightness-agent: attached to xnulinux Display Backlight (seq=%llu)\n",
            (unsigned long long)g_last_seq);
    return 0;
}

int main(int argc, char **argv)
{
    @autoreleasepool {
        const char *host = (argc >= 2) ? argv[1] : "192.168.77.1";
        int port = (argc >= 3) ? atoi(argv[2]) : 47131;

        void *ds = dlopen("/System/Library/PrivateFrameworks/DisplayServices.framework/DisplayServices", RTLD_NOW);
        if (ds) {
            p_can_change = (ds_can_change_fn)dlsym(ds, "DisplayServicesCanChangeBrightness");
            p_get_brt    = (ds_get_brt_fn)dlsym(ds, "DisplayServicesGetBrightness");
            p_set_brt    = (ds_set_brt_fn)dlsym(ds, "DisplayServicesSetBrightness");
        }
        if (!p_get_brt || !p_set_brt) {
            fprintf(stderr, "xnu-brightness-agent: DisplayServices symbols missing\n");
            return 1;
        }

        g_sock = socket(AF_INET, SOCK_DGRAM, 0);
        if (g_sock < 0) {
            perror("socket");
            return 1;
        }
        memset(&g_host_addr, 0, sizeof(g_host_addr));
        g_host_addr.sin_family = AF_INET;
        g_host_addr.sin_port = htons((uint16_t)port);
        inet_pton(AF_INET, host, &g_host_addr.sin_addr);

        g_boot_ms = now_ms();
        dispatch_queue_t q = dispatch_queue_create("local.xnulinux.xnu-brightness", DISPATCH_QUEUE_SERIAL);

        /* UDP receive handler (host -> guest) */
        dispatch_source_t rx = dispatch_source_create(DISPATCH_SOURCE_TYPE_READ, (uintptr_t)g_sock, 0, q);
        dispatch_source_set_event_handler(rx, ^{
            uint8_t buf[128];
            ssize_t n = recv(g_sock, buf, sizeof(buf), 0);
            if (n < (ssize_t)sizeof(struct xbr_pkt))
                return;
            struct xbr_pkt pkt;
            memcpy(&pkt, buf, sizeof(pkt));
            if (memcmp(pkt.magic, XBR_MAGIC, 4) != 0)
                return;
            if (pkt.type == XBR_TYPE_SET)
                apply_host_level(pkt.level);
        });
        dispatch_resume(rx);

        /* Periodic hello / attach retry until synced, then gentle 30s keepalive */
        dispatch_source_t timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, q);
        dispatch_source_set_timer(timer, dispatch_time(DISPATCH_TIME_NOW, 0), 2ULL * NSEC_PER_SEC, 200ULL * NSEC_PER_MSEC);
        __block uint64_t last_hello_ms = 0;
        dispatch_source_set_event_handler(timer, ^{
            if (g_hid_svc == IO_OBJECT_NULL)
                attach_backlight_hid(q);
            uint64_t now = now_ms();
            uint64_t interval = g_host_synced ? 30000ULL : 2000ULL;
            if (now - last_hello_ms >= interval) {
                last_hello_ms = now;
                send_pkt(XBR_TYPE_HELLO, 0);
            }
        });
        dispatch_resume(timer);

        dispatch_main();
    }
    return 0;
}
