// The parts of the Lilu plugin (src/IntelBTUnified.cpp) that can run on the host: the hook of
// IOUSBHostDevice::deviceRequest, the patches of bluetoothd as its pages are validated, and the eviction of patched pages
// before a pagein, with real threads.

#include <algorithm>
#include <cassert>
#include <chrono>
#include <climits>
#include <condition_variable>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>
#include <sys/types.h>

#include "HostDefaults.h"

static int g_fail = 0, g_checks = 0;
#define CHECK(c) do { g_checks++; if (!(c)) { g_fail++; fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #c); } } while (0)

// ---------------------------------------------------------------- what the plugin uses
typedef int IOReturn;
typedef uint64_t IOByteCount;
enum { kIOReturnSuccess = 0, kIOReturnNoMemory = 1, kIOReturnError = 2 };
enum { kIODirectionOut = 2 };
static std::vector<std::string> g_log;
static bool g_inHook = false;       // cs_validate_page and vnode_pagein must not log
static void SYSLOG(const char *, const char *fmt, ...) {
    char line[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    CHECK(!g_inHook);
    g_log.push_back(line);
}
#define DBGLOG(...) ((void)0)
#define MODULE_IBTP "ibtp"
#define MODULE_BTLFX "btlfx"
#define FunctionCast(x, y) reinterpret_cast<decltype(&x)>(y)
#define USBToHost16(x) (x)
typedef uintptr_t mach_vm_address_t;
template <typename T> static T min(T a, T b) { return a < b ? a : b; }
static void IOSleep(unsigned) {}
static void read_random(void *p, unsigned n) { for (unsigned i = 0; i < n; i++) static_cast<uint8_t *>(p)[i] = (uint8_t)(i * 37 + 11); }
enum KernelVersion { Monterey = 21, Ventura, Sonoma, Sequoia, Tahoe };
static KernelVersion g_kernel = Sequoia;
static KernelVersion getKernelVersion() { return g_kernel; }

struct OSObject { virtual ~OSObject() {} };
#define OSDynamicCast(t, o) dynamic_cast<t *>(o)
struct IOService : OSObject {};
struct IOMemoryDescriptor {
    std::vector<uint8_t> bytes;
    int prepared = 0;
    IOReturn prepare(int) { prepared++; return kIOReturnSuccess; }
    IOReturn complete(int) { prepared--; return kIOReturnSuccess; }
    IOByteCount getLength() { return bytes.size(); }
    void readBytes(IOByteCount from, void *to, IOByteCount n) { assert(prepared > 0); memcpy(to, bytes.data() + from, n); }
    void release() { delete this; }
};
struct IOBufferMemoryDescriptor : IOMemoryDescriptor {
    static IOBufferMemoryDescriptor *withBytes(const void *p, size_t n, int) {
        auto d = new IOBufferMemoryDescriptor;
        d->bytes.assign((const uint8_t *)p, (const uint8_t *)p + n);
        return d;
    }
};
struct IOUSBHostCompletion {};
namespace StandardUSB {
struct DeviceRequest { uint8_t bmRequestType, bRequest; uint16_t wValue, wIndex, wLength; };
struct DeviceDescriptor { uint16_t idVendor, idProduct; };
}
enum { kRequestDirectionOut = 0, kRequestTypeClass = 1, kRequestRecipientInterface = 1 };
enum { kDeviceRequestDirectionMask = 0x80, kDeviceRequestDirectionPhase = 7, kDeviceRequestTypeMask = 0x60, kDeviceRequestTypePhase = 5 };
static uint8_t makeDeviceRequestbmRequestType(int d, int t, int r) { return (uint8_t)(d << 7 | t << 5 | r); }
struct IOUSBHostDevice : IOService {
    StandardUSB::DeviceDescriptor desc {0x8087, 0x0026};
    const StandardUSB::DeviceDescriptor *getDeviceDescriptor() { return &desc; }
};
struct IbtDevice { uint16_t pid; uint8_t gen; };
static const IbtDevice kIbtDevices[] = {{0x0026, 2}};
IbtHostDefaults ibtHostDefaults;
bool ibtHostDefaultsReady;

// the file cache, as XNU has it: ubc_msync waits without a limit for a busy page (memory_object_lock_page():
// MEMORY_OBJECT_LOCK_RESULT_MUST_BLOCK), and a page is busy from the UPL inside vnode_pagein until it has been read, not
// before: vm_fault_page() frees the page of the fault before it calls the pager
static constexpr size_t PAGE_SIZE = 4096;
typedef void *vnode_t;
typedef void *upl_t;
typedef uint32_t upl_offset_t, upl_size_t;
typedef uint64_t vm_object_offset_t;
typedef int errno_t;
typedef void *thread_call_t;
#define UBC_INVALIDATE 4
struct IOLock { std::mutex m; };
static void IOLockLock(IOLock *l) { l->m.lock(); }
static void IOLockUnlock(IOLock *l) { l->m.unlock(); }
static void IOLockFree(IOLock *) {}
static void IOFree(void *, size_t) {}
typedef void *thread_call_param_t;
static int g_reports = 0;           // the thread call is only noted: logs are for later
static void thread_call_enter(thread_call_t) { g_reports++; }
typedef void *memory_object_t;
typedef uint64_t memory_object_offset_t;
#define UNLIKELY(x) (x)
#define ADDPR(x) x
#define arrsize(x) (sizeof(x) / sizeof(*(x)))
struct { std::map<std::string, unsigned long long> p; void setProperty(const char *k, unsigned long long v, int) { p[k] = v; } } g_service, *selfInstance = &g_service;
struct BaseDeviceInfo { char boardIdentifier[48] = "Mac-27AD2F918AE68F61"; static BaseDeviceInfo &get() { static BaseDeviceInfo i; return i; } };
enum { KERN_SUCCESS = 0 };
struct MachInfo { static int setKernelWriting(bool, int) { return KERN_SUCCESS; } };
#define lilu_os_memcpy memcpy
static const char *g_path;
static int vn_getpath(vnode_t, char *path, int *len) { snprintf(path, *len, "%s", g_path); return 0; }

// as in Lilu
struct KernelPatcher {
    static constexpr int kernelWriteLock = 0;
    static bool findPattern(const void *pattern, const void *mask, size_t size, const void *data, size_t dataSize, size_t *offset) {
        auto p = (const uint8_t *)pattern, m = (const uint8_t *)mask, d = (const uint8_t *)data;
        for (size_t o = *offset; size && dataSize >= size && o <= dataSize - size; o++) {
            size_t i = 0;
            while (i < size && (m ? d[o + i] & m[i] : d[o + i]) == p[i]) i++;
            if (i == size) { *offset = o; return true; }
        }
        return false;
    }
    static bool findAndReplaceWithMask(void *data, size_t dataSize, const void *find, size_t findSize, const void *findMask, size_t, const void *replace, size_t replaceSize, const void *replaceMask, size_t, size_t count = 0, size_t = 0) {
        size_t o = 0, n = 0;
        while ((count == 0 || n < count) && findPattern(find, findMask, findSize, data, dataSize, &o)) {
            for (size_t i = 0; i < replaceSize; i++) {
                uint8_t k = replaceMask ? ((const uint8_t *)replaceMask)[i] : 0xff, &b = ((uint8_t *)data)[o + i];
                b = (b & ~k) | (((const uint8_t *)replace)[i] & k);
            }
            o += findSize;
            n++;
        }
        return n > 0;
    }
    static bool findAndReplace(void *data, size_t dataSize, const void *find, size_t findSize, const void *replace, size_t replaceSize) {
        return findAndReplaceWithMask(data, dataSize, find, findSize, nullptr, 0, replace, replaceSize, nullptr, 0);
    }
};

#include "plugin.inc"

// ---------------------------------------------------------------- the HCI hook
typedef std::vector<uint8_t> Bytes;
static std::vector<Bytes> g_sent;
static bool g_failRandom = false;
static IOReturn realDeviceRequest(void *, IOService *, StandardUSB::DeviceRequest &r, void *data, IOMemoryDescriptor *d, unsigned int &, IOUSBHostCompletion *, unsigned int timeout) {
    Bytes b = d ? d->bytes : Bytes((uint8_t *)data, (uint8_t *)data + r.wLength);
    if (g_failRandom && b[0] == 0x05 && b[1] == 0x20) return kIOReturnError;
    g_sent.push_back(b);
    (void)timeout;
    return kIOReturnSuccess;
}
// what reaches the controller when bluetoothd sends command
static std::vector<Bytes> host(IOUSBHostDevice &dev, Bytes command, bool descriptor = true, uint8_t request = 0) {
    StandardUSB::DeviceRequest r {0x20, request, 0, 0, (uint16_t)command.size()};
    unsigned int len = (unsigned)command.size();
    IOMemoryDescriptor d;
    d.bytes = command;
    g_sent.clear();
    CHECK(newHostDeviceRequest(&dev, nullptr, r, descriptor ? nullptr : command.data(), descriptor ? &d : nullptr, len, nullptr, 0) == kIOReturnSuccess);
    CHECK(!g_sent.empty() && g_sent.back() == command && d.prepared == 0);
    g_sent.pop_back();
    return g_sent;
}

static void hciHook() {
    const Bytes reset {0x03, 0x0c, 0}, scan {0x0b, 0x20, 7, 1, 0x60, 0, 0x30, 0, 1, 0}, extScan {0x41, 0x20, 8, 1, 0, 1, 1, 0x60, 0, 0x30, 0};
    const Bytes address {0x05, 0x20, 6, 1, 2, 3, 4, 5, 0xc6};
    IOUSBHostDevice dev, other;
    other.desc.idProduct = 0x1234;
    oldHostDeviceRequest = (mach_vm_address_t)realDeviceRequest;
    makeRandomAddressCommand();
    const Bytes ours(randomAddrCmd, randomAddrCmd + sizeof(randomAddrCmd));
    CHECK(ours[0] == 0x05 && ours[1] == 0x20 && ours[2] == 6 && (ours[8] & 0xc0) == 0xc0);

    for (bool descriptor : {true, false}) {
        host(dev, reset, descriptor);
        CHECK(host(other, scan, descriptor).empty());
        CHECK(host(dev, scan, descriptor) == std::vector<Bytes>{ours});
        CHECK(host(dev, scan, descriptor).empty());
        host(dev, reset, descriptor);
        CHECK(host(dev, scan, descriptor, 0xe0) == std::vector<Bytes>{ours});
        // an address chosen by bluetoothd is not replaced, until the next reset
        host(dev, reset, descriptor);
        host(dev, address, descriptor);
        CHECK(host(dev, scan, descriptor).empty());
        host(dev, reset, descriptor);
        CHECK(host(dev, scan, descriptor).size() == 1);
    }
    // a failed one is tried again with the next scan
    host(dev, reset);
    g_failRandom = true;
    CHECK(host(dev, scan).empty());
    g_failRandom = false;
    CHECK(host(dev, scan).size() == 1);

    // -ibthostdefaults
    const Bytes policy {0x0f, 0x08, 2, 5, 0}, length {0x24, 0x20, 4, 0xfb, 0, 0x90, 0x42}, phy {0x31, 0x20, 3, 0, 3, 3};
    host(dev, reset);
    ibtHostDefaults = {5, 251, 17040, 3};
    ibtHostDefaultsReady = true;
    CHECK(host(dev, scan) == std::vector<Bytes>{ours});     // off
    hostDefaultsEnabled = true;
    host(dev, reset);
    CHECK((host(dev, scan) == std::vector<Bytes>{ours, policy, length, phy}));
    CHECK(host(dev, scan).empty() && host(dev, extScan).empty());
    host(dev, reset);
    host(dev, length);
    host(dev, policy);
    CHECK(host(dev, extScan) == std::vector<Bytes>{phy});
}

// ---------------------------------------------------------------- validation and patches
typedef std::vector<uint8_t> Page;
static Page page(std::vector<std::pair<size_t, Bytes>> content) {
    Page p(PAGE_SIZE, 0x90);
    for (auto &c : content) std::copy(c.second.begin(), c.second.end(), p.begin() + c.first);
    return p;
}
static Page g_signed;       // what the signature covers
static bool g_unsigned = false;
static void realValidate(vnode_t, memory_object_t, memory_object_offset_t, const void *data, int *validated, int *tainted, int *nx) {
    *validated = !g_unsigned;
    *tainted = memcmp(data, g_signed.data(), PAGE_SIZE) != 0;
    *nx = 0;
}
// the page as bluetoothd gets it, read from the disk at offset
static Page load(const Page &original, uint64_t offset, bool good = true) {
    Page p = original;
    g_signed = good ? original : Page(PAGE_SIZE, 0);
    int validated = 0, tainted = 0, nx = 0;
    g_inHook = true;
    patched_cs_validate_page(&g_path, nullptr, offset, p.data(), &validated, &tainted, &nx);
    g_inHook = false;
    return p;
}
static std::vector<std::string> logged() {
    g_log.clear();
    report(nullptr, nullptr);
    return g_log;
}
static void newBoot(const char *build, bool forced = false) {
    osBuild = build;
    a2dpForced = forced;
    shouldPatchA2DPCheck = true;
    a2dpDecision = 0;
    a2dpSite = a2dpRefusedSite = 0;
    appliedPatches = loggedPatches = 0;
    a2dpBuildLogged = a2dpSiteLogged = false;
}
static bool has(const std::vector<std::string> &log, const char *text) {
    return std::count_if(log.begin(), log.end(), [&](const std::string &l) { return l.find(text) != std::string::npos; }) == 1;
}

static void validation() {
    const Bytes gate {0x45, 0x85, 0xf6, 0x74, 0x25, 0x48, 0x8d, 0x05, 0xaa, 0xbb, 0xcc, 0xdd, 0x48, 0x8b, 0x18, 0x48, 0x89, 0xdf, 0xbe, 0x10, 0, 0, 0};
    const Bytes open {0x45, 0x31, 0xf6, 0xeb, 0x25, 0x48, 0x8d, 0x05, 0xaa, 0xbb, 0xcc, 0xdd, 0x48, 0x8b, 0x18, 0x48, 0x89, 0xdf, 0xbe, 0x10, 0, 0, 0};
    Bytes fault = gate;     // "Unable to get firmware image file buffer" on 24H232
    fault[19] = 0x11;
    const Bytes vendor {0x81, 0xfa, 0x5c, 0x0a, 0, 0, 0x74}, vendorPatched {0x81, 0xfa, 0x5c, 0x0a, 0, 0, 0xeb};
    int call;
    orig_cs_validate = (mach_vm_address_t)realValidate;
    reportCall = &call;
    g_path = "/usr/sbin/bluetoothd";

    for (bool table : {false, true}) {
        static IOLock lock;
        static std::vector<uint8_t> block(kPatchedPagesBlockSize);
        if (table) {
            patchedPagesLock = &lock;
            revalidateEnabled = true;
            vnodeVid = [](vnode_t) -> uint32_t { return 7; };
            for (size_t i = 0; i < kMaxPatchedPages; i++) {
                patchedPages[i].original = &block[2 * i * PAGE_SIZE];
                patchedPages[i].patched = &block[(2 * i + 1) * PAGE_SIZE];
            }
            scratchPage = &block[kMaxPatchedPages * 2 * PAGE_SIZE];
        }
        // the gate is patched and the other error path is not; every vendor check of the page is
        newBoot("24H232");
        CHECK(load(page({{10, fault}, {100, gate}, {200, vendor}, {300, vendor}}), 0x3ea000) ==
              page({{10, fault}, {100, open}, {200, vendorPatched}, {300, vendorPatched}}));
        auto log = logged();
        CHECK(log.size() == 2 && has(log, "patched /usr/sbin/bluetoothd: fast-connect A2DP gate") && has(log, "patched /usr/sbin/bluetoothd: vendor check"));
        // read again: the same place, nothing new in the log. Another place is left alone
        CHECK(load(page({{100, gate}}), 0x3ea000) == page({{100, open}}) && logged().empty());
        CHECK(load(page({{100, gate}}), 0x3eb000) == page({{100, gate}}));
        CHECK(load(page({{100, gate}}), 0x3ec000) == page({{100, gate}}));
        log = logged();
        CHECK(log.size() == 1 && has(log, "also matches at 0x3eb064"));
        // twice in a page: neither
        newBoot("24H232");
        CHECK(load(page({{100, gate}, {500, gate}}), 0x1000) == page({{100, gate}, {500, gate}}));
        // a build that has not been checked: the other patches only
        newBoot("25G450");
        CHECK(load(page({{100, gate}, {200, vendor}}), 0x1000) == page({{100, gate}, {200, vendorPatched}}));
        newBoot("25G450", true);
        CHECK(load(page({{100, gate}}), 0x1000) == page({{100, open}}));
        // osversion is written after the boot has begun
        static char build[256];
        build[0] = 0;
        newBoot(build);
        CHECK(load(page({{100, gate}}), 0x1000) == page({{100, gate}}) && a2dpDecision == 0);
        strcpy(build, "24H232");
        CHECK(load(page({{100, gate}}), 0x1000) == page({{100, open}}));
        // the longer name of another build is another build
        newBoot("24H2321");
        CHECK(load(page({{100, gate}}), 0x1000) == page({{100, gate}}));
        // macOS 13: with ebx
        g_kernel = Ventura;
        newBoot("22H1", true);
        const Bytes gate13(gate.begin() + 1, gate.end());
        Bytes ebx = gate13, ebxOpen = gate13;
        ebx[1] = 0xdb; ebxOpen[0] = 0x31; ebxOpen[1] = 0xdb; ebxOpen[2] = 0xeb;
        CHECK(load(page({{100, ebx}}), 0x1000) == page({{100, ebxOpen}}));
        g_kernel = Sequoia;
        // off
        newBoot("24H232");
        shouldPatchA2DPCheck = false;
        CHECK(load(page({{100, gate}}), 0x1000) == page({{100, gate}}));
        // pages that did not pass the validation, and other files
        CHECK(load(page({{200, vendor}}), 0x2000, false) == page({{200, vendor}}));
        g_unsigned = true;
        CHECK(load(page({{200, vendor}}), 0x2000) == page({{200, vendor}}));
        g_unsigned = false;
        g_path = "/usr/sbin/bluetoothx";
        CHECK(load(page({{200, vendor}}), 0x2000) == page({{200, vendor}}));
        g_path = "/usr/sbin/bluetoothd";
    }
    // a page still in memory with the patches is validated with its original bytes and patched again
    const Page original = page({{200, vendor}});
    Page p = load(original, 0x7000);
    logged();
    int validated = 0, tainted = 0, nx = 0;
    g_inHook = true;
    patched_cs_validate_page(&g_path, nullptr, 0x7000, p.data(), &validated, &tainted, &nx);
    patched_cs_validate_page(&g_path, nullptr, 0x7000, p.data(), &validated, &tainted, &nx);
    g_inHook = false;
    CHECK(validated && !tainted && p == page({{200, vendorPatched}}));
    auto log = logged();
    CHECK(log.size() == 1 && has(log, "page 0x7000 of bluetoothd was validated again") && has(log, "validation ok"));
    CHECK(g_service.p["Revalidations"] == 2 && g_service.p["RevalidationFailures"] == 0 && logged().empty());
    newBoot("25G450");
    load(page({{1, gate}}), 0x1000);
    CHECK(has(logged(), "macOS build 25G450 has not been checked"));
    for (auto &r : patchedPages) r.vp = nullptr;
    patchedPageCount = patchedPageNext = 0;
}

// ---------------------------------------------------------------- pageins
static std::mutex g_cache;
static std::condition_variable g_cacheChanged;
static std::set<off_t> g_busy, g_resident;
static bool g_stuck = false;
static constexpr auto kStuck = std::chrono::seconds(2);

static errno_t fakeMsync(vnode_t, off_t from, off_t, off_t *, int) {
    std::unique_lock<std::mutex> l(g_cache);
    if (!g_cacheChanged.wait_for(l, kStuck, [&] { return !g_busy.count(from); })) g_stuck = true;
    g_resident.erase(from);
    return 0;
}
static uint32_t fakeVid(vnode_t) { return 7; }
static int realPagein(vnode_t, upl_t, upl_offset_t, vm_object_offset_t page, upl_size_t, int, int *) {
    {
        std::unique_lock<std::mutex> l(g_cache);
        g_cacheChanged.wait(l, [&] { return !g_busy.count((off_t)page); });
        g_busy.insert((off_t)page);
    }
    std::this_thread::sleep_for(std::chrono::microseconds(200));
    { std::lock_guard<std::mutex> l(g_cache); g_busy.erase((off_t)page); g_resident.insert((off_t)page); }
    g_cacheChanged.notify_all();
    return 0;
}

static void fault(vnode_t vp, off_t page, std::function<void()> ready) {
    ready();
    int err = 0;
    patched_vnode_pagein(vp, nullptr, 0, (vm_object_offset_t)page, PAGE_SIZE, 0, &err);
}

static void pageins() {
    static IOLock lock;
    static std::vector<uint8_t> block(kMaxPatchedPages * 2 * PAGE_SIZE), bytes(PAGE_SIZE);
    int file, otherFile;
    vnode_t vp = &file;
    patchedPagesLock = &lock;
    for (size_t i = 0; i < kMaxPatchedPages; i++) {
        patchedPages[i].original = &block[2 * i * PAGE_SIZE];
        patchedPages[i].patched = &block[(2 * i + 1) * PAGE_SIZE];
    }
    ubcMsync = fakeMsync;
    vnodeVid = fakeVid;
    orig_vnode_pagein = (mach_vm_address_t)realPagein;
    auto now = [] {};

    // two patched pages in one 64 KB chunk (0x20000), one in the next
    const off_t p1 = 0x21000, p2 = 0x2c000, p3 = 0x31000, neighbour = 0x25000;
    for (off_t p : {p1, p2, p3}) { rememberPatchedPage(vp, 7, p, bytes.data(), bytes.data()); g_resident.insert(p); }

    fault(&otherFile, neighbour, now);
    CHECK(g_resident.count(p1) && g_resident.count(p2) && g_resident.count(p3));
    g_inHook = true;
    fault(vp, neighbour, now);
    g_inHook = false;
    CHECK(has(logged(), "evicted patched page 0x21000 before pagein 0x25000+0x1000"));
    CHECK(!g_resident.count(p1) && !g_resident.count(p2) && g_resident.count(p3));
    // loading a patched page evicts the other one of its chunk
    g_resident.insert(p2);
    fault(vp, p1, now);
    CHECK(!g_resident.count(p2) && g_resident.count(p1));

    // all at once: nobody may wait for ever
    for (int i = 0; i < 50 && !g_stuck; i++) {
        std::mutex m;
        std::condition_variable cv;
        int arrived = 0;
        auto together = [&] {
            std::unique_lock<std::mutex> l(m);
            if (++arrived == 3) cv.notify_all();
            cv.wait(l, [&] { return arrived == 3; });
        };
        std::thread a(fault, vp, p1, together), b(fault, vp, p2, together), c(fault, vp, neighbour, together);
        a.join(); b.join(); c.join();
    }
    CHECK(!g_stuck && g_busy.empty());

    // more pages than the table holds
    for (off_t p = 0; p < (off_t)(3 * kMaxPatchedPages); p++) rememberPatchedPage(vp, 7, p * PAGE_SIZE, bytes.data(), bytes.data());
    CHECK(patchedPageCount == kMaxPatchedPages);
}

int main() {
    hciHook();
    validation();
    pageins();
    printf("plugin: %d checks, %d failures\n", g_checks, g_fail);
    return g_fail != 0;
}
