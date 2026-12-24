// The parts of the Lilu plugin (src/IntelBTUnified.cpp) that can run on the host: the hook of
// IOUSBHostDevice::deviceRequest, and the eviction of patched pages before a pagein with real threads.

#include <algorithm>
#include <cassert>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <map>
#include <mutex>
#include <set>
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
#define SYSLOG(...) ((void)0)
#define DBGLOG(...) ((void)0)
#define MODULE_IBTP "ibtp"
#define MODULE_BTLFX "btlfx"
#define FunctionCast(x, y) reinterpret_cast<decltype(&x)>(y)
#define USBToHost16(x) (x)
typedef uintptr_t mach_vm_address_t;
template <typename T> static T min(T a, T b) { return a < b ? a : b; }
static void IOSleep(unsigned) {}
static void read_random(void *p, unsigned n) { for (unsigned i = 0; i < n; i++) static_cast<uint8_t *>(p)[i] = (uint8_t)(i * 37 + 11); }
enum KernelVersion { Monterey = 21, Sequoia = 24 };
static KernelVersion getKernelVersion() { return Sequoia; }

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
static void thread_call_enter(thread_call_t) {}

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
    fault(vp, neighbour, now);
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
    pageins();
    printf("plugin: %d checks, %d failures\n", g_checks, g_fail);
    return g_fail != 0;
}
