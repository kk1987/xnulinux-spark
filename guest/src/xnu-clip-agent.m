// Bidirectional clipboard agent for xnulinux macOS guest.
// Connects to Linux host xnu-clipd (192.168.77.1:19877) and syncs UTF-8 text and PNG images.
// Build (in the guest): clang -O2 -fobjc-arc -framework AppKit -o xnu-clip-agent xnu-clip-agent.m
// Install: /usr/local/bin/xnu-clip-agent + guest/LaunchAgents/local.xnulinux.xnu-clipboard.plist
#import <AppKit/AppKit.h>
#import <CommonCrypto/CommonDigest.h>
#import <Foundation/Foundation.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <unistd.h>

#if !__has_feature(objc_arc)
#error "build with -fobjc-arc: the globals below hold autoreleased objects"
#endif

static const uint8_t kKindText = 1;
static const uint8_t kKindPNG  = 2;
static const uint32_t kMaxBytes = 32 * 1024 * 1024;

static NSData *gLastHash = nil;
static NSInteger gLastChangeCount = -1;
static int gSock = -1;
static NSLock *gLock = nil;

static NSData *hashItem(uint8_t kind, NSData *data) {
    CC_SHA256_CTX ctx;
    CC_SHA256_Init(&ctx);
    CC_SHA256_Update(&ctx, &kind, 1);
    if (data.length > 0)
        CC_SHA256_Update(&ctx, data.bytes, (CC_LONG)data.length);
    uint8_t digest[CC_SHA256_DIGEST_LENGTH];
    CC_SHA256_Final(digest, &ctx);
    return [NSData dataWithBytes:digest length:sizeof(digest)];
}

static BOOL sendAll(int fd, const void *buf, size_t len) {
    const uint8_t *p = (const uint8_t *)buf;
    size_t sent = 0;
    while (sent < len) {
        ssize_t n = send(fd, p + sent, len - sent, 0);
        if (n <= 0) return NO;
        sent += (size_t)n;
    }
    return YES;
}

static BOOL recvAll(int fd, void *buf, size_t len) {
    uint8_t *p = (uint8_t *)buf;
    size_t got = 0;
    while (got < len) {
        ssize_t n = recv(fd, p + got, len - got, 0);
        if (n <= 0) return NO;
        got += (size_t)n;
    }
    return YES;
}

static void sendFrame(uint8_t kind, NSData *data) {
    if (!data || data.length == 0 || data.length > kMaxBytes) return;
    uint8_t hdr[5];
    hdr[0] = kind;
    uint32_t beLen = htonl((uint32_t)data.length);
    memcpy(hdr + 1, &beLen, 4);
    [gLock lock];
    int fd = gSock;
    BOOL ok = (fd >= 0) && sendAll(fd, hdr, 5) && sendAll(fd, data.bytes, data.length);
    if (!ok && fd >= 0) {
        shutdown(fd, SHUT_RDWR);
    }
    [gLock unlock];
}

static void applyFromHost(uint8_t kind, NSData *data) {
    NSData *h = hashItem(kind, data);
    dispatch_sync(dispatch_get_main_queue(), ^{
        [gLock lock];
        BOOL same = (gLastHash && [gLastHash isEqualToData:h]);
        if (!same) gLastHash = h;
        [gLock unlock];
        if (same) return;

        NSPasteboard *pb = [NSPasteboard generalPasteboard];
        [pb clearContents];
        if (kind == kKindPNG) {
            [pb setData:data forType:NSPasteboardTypePNG];
        } else {
            NSString *s = [[NSString alloc] initWithData:data encoding:NSUTF8StringEncoding];
            if (s) [pb setString:s forType:NSPasteboardTypeString];
        }
        [gLock lock];
        gLastChangeCount = pb.changeCount;
        [gLock unlock];
    });
}

static void checkLocalPasteboard(void) {
    NSPasteboard *pb = [NSPasteboard generalPasteboard];
    NSInteger cc = pb.changeCount;
    [gLock lock];
    BOOL unchanged = (cc == gLastChangeCount);
    if (!unchanged) gLastChangeCount = cc;
    [gLock unlock];
    if (unchanged) return;

    uint8_t kind = 0;
    NSData *payload = nil;

    NSData *png = [pb dataForType:NSPasteboardTypePNG];
    if (png && png.length > 0 && png.length <= kMaxBytes) {
        kind = kKindPNG;
        payload = png;
    } else {
        NSData *tiff = [pb dataForType:NSPasteboardTypeTIFF];
        if (tiff && tiff.length > 0) {
            NSBitmapImageRep *rep = [NSBitmapImageRep imageRepWithData:tiff];
            NSData *conv = [rep representationUsingType:NSBitmapImageFileTypePNG properties:@{}];
            if (conv && conv.length > 0 && conv.length <= kMaxBytes) {
                kind = kKindPNG;
                payload = conv;
            }
        }
    }
    if (!payload) {
        NSString *s = [pb stringForType:NSPasteboardTypeString];
        if (s && s.length > 0) {
            NSData *utf8 = [s dataUsingEncoding:NSUTF8StringEncoding];
            if (utf8 && utf8.length > 0 && utf8.length <= kMaxBytes) {
                kind = kKindText;
                payload = utf8;
            }
        }
    }
    if (!payload) return;

    NSData *h = hashItem(kind, payload);
    [gLock lock];
    BOOL same = (gLastHash && [gLastHash isEqualToData:h]);
    if (!same) gLastHash = h;
    [gLock unlock];
    if (!same) sendFrame(kind, payload);
}

static void readerLoop(const char *host, int port) {
    for (;;) {
        int fd = socket(AF_INET, SOCK_STREAM, 0);
        if (fd < 0) { sleep(2); continue; }
        int one = 1;
        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
        struct sockaddr_in sa;
        memset(&sa, 0, sizeof(sa));
        sa.sin_family = AF_INET;
        sa.sin_port = htons((uint16_t)port);
        inet_pton(AF_INET, host, &sa.sin_addr);
        if (connect(fd, (struct sockaddr *)&sa, sizeof(sa)) != 0) {
            close(fd);
            sleep(2);
            continue;
        }
        [gLock lock];
        gSock = fd;
        [gLock unlock];

        for (;;) {
            uint8_t hdr[5];
            if (!recvAll(fd, hdr, 5)) break;
            uint8_t kind = hdr[0];
            uint32_t beLen = 0;
            memcpy(&beLen, hdr + 1, 4);
            uint32_t len = ntohl(beLen);
            if (len > kMaxBytes || (kind != kKindText && kind != kKindPNG)) break;
            NSMutableData *buf = [NSMutableData dataWithLength:len];
            if (len > 0 && !recvAll(fd, buf.mutableBytes, len)) break;
            @autoreleasepool {
                applyFromHost(kind, buf);
            }
        }
        [gLock lock];
        if (gSock == fd) gSock = -1;
        [gLock unlock];
        close(fd);
        sleep(1);
    }
}

int main(int argc, const char **argv) {
    @autoreleasepool {
        signal(SIGPIPE, SIG_IGN);
        gLock = [[NSLock alloc] init];
        gLastChangeCount = [NSPasteboard generalPasteboard].changeCount;
        const char *host = (argc > 1) ? argv[1] : "192.168.77.1";
        int port = (argc > 2) ? atoi(argv[2]) : 19877;

        dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
            readerLoop(host, port);
        });

        NSTimer *timer = [NSTimer scheduledTimerWithTimeInterval:0.15
                                                         repeats:YES
                                                           block:^(__unused NSTimer *t) {
            checkLocalPasteboard();
        }];
        [[NSRunLoop currentRunLoop] addTimer:timer forMode:NSRunLoopCommonModes];
        [[NSRunLoop currentRunLoop] run];
    }
    return 0;
}
