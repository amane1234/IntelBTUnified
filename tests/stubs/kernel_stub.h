// The parts of the kernel and of IOUSBHostFamily that src/driver uses, for driver_sim.cpp. Time is simulated: it
// only advances while something waits. The USB classes hand everything to the simulated controller (FakeChip).
#pragma once
#include <cstdarg>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>
#include <sys/types.h>
#include <errno.h>

typedef uint8_t UInt8;
typedef uint16_t UInt16;
typedef uint32_t UInt32;
typedef int IOReturn;
typedef uint32_t IOOptionBits;
typedef uint64_t AbsoluteTime;
enum : IOReturn {
    kIOReturnSuccess = 0, kIOReturnError = 0x2bc, kIOReturnNoMemory, kIOReturnTimeout, kIOReturnNotReady,
    kIOReturnInvalid, kIOReturnNotResponding, kIOReturnAborted, kIOUSBPipeStalled, kIOReturnUnderrun
};
#define OSSwapHostToLittleInt16(x) ((uint16_t)(x))
#define OSSwapHostToLittleInt32(x) ((uint32_t)(x))
#define OSSwapLittleToHostInt16(x) ((uint16_t)(x))
#define OSSwapLittleToHostConstInt16(x) ((uint16_t)(x))
#define OSSwapLittleToHostConstInt32(x) ((uint32_t)(x))
#define OSSwapInt16(x) __builtin_bswap16(x)

extern bool g_verbose;
static inline void IOLog(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static inline void IOLog(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    if (g_verbose) vfprintf(stderr, fmt, ap);
    va_end(ap);
}
static inline void *IOMalloc(size_t n) { return malloc(n); }
static inline void IOFree(void *p, size_t) { free(p); }
static inline uint32_t min(uint32_t a, uint32_t b) { return a < b ? a : b; }
static inline size_t sim_strlcpy(char *d, const char *s, size_t n) { snprintf(d, n, "%s", s); return strlen(s); }
#define strlcpy sim_strlcpy

// ---- time, in ns
extern uint64_t g_now;
#define kMillisecondScale 1000000u
static inline void clock_interval_to_deadline(uint32_t n, uint32_t scale, uint64_t *out) { *out = g_now + (uint64_t)n * scale; }
static inline void clock_get_uptime(uint64_t *out) { *out = g_now; }
static inline void absolutetime_to_nanoseconds(uint64_t abs, uint64_t *ns) { *ns = abs; }
static inline void IOSleep(unsigned ms) { g_now += (uint64_t)ms * kMillisecondScale; }

// ---- locks: single threaded, so only the balance is checked
struct IOLock { int held = 0; };
enum { THREAD_AWAKENED, THREAD_TIMED_OUT, THREAD_INTERRUPTIBLE, THREAD_UNINT };
static inline IOLock *IOLockAlloc() { return new IOLock; }
static inline void IOLockFree(IOLock *l) { delete l; }
static inline void IOLockLock(IOLock *l) { if (l->held++) abort(); }
static inline void IOLockUnlock(IOLock *l) { if (--l->held) abort(); }
static inline void IOLockWakeup(IOLock *, void *, bool) {}
static inline int IOLockSleepDeadline(IOLock *l, void *, uint64_t deadline, int) {
    if (!l->held) abort();
    if (g_now < deadline) g_now = deadline;
    return THREAD_TIMED_OUT;
}

// ---- libkern objects
class OSObject {
    int refs = 1;
public:
    static void *operator new(size_t n) { return calloc(1, n); }
    static void operator delete(void *p) { ::free(p); }
    virtual ~OSObject() {}
    virtual bool init() { return true; }
    virtual void free() { delete this; }
    void retain() { refs++; }
    void release() { if (--refs == 0) free(); }
};
#define OSDeclareAbstractStructors(c)
#define OSDeclareDefaultStructors(c)
#define OSDefineMetaClassAndAbstractStructors(c, s)
#define OSDefineMetaClassAndStructors(c, s)
#define OSDynamicCast(t, o) dynamic_cast<t *>(o)
#define OSSafeReleaseNULL(x) do { if (x) { (x)->release(); (x) = nullptr; } } while (0)

class OSData : public OSObject {
    uint8_t *p; size_t n;
public:
    static OSData *withBytes(const void *b, unsigned len) {
        auto d = new OSData;
        d->p = (uint8_t *)malloc(len);
        memcpy(d->p, b, d->n = len);
        return d;
    }
    ~OSData() { ::free(p); }
    void *getBytesNoCopy() { return p; }
    unsigned getLength() { return (unsigned)n; }
};
class OSIterator : public OSObject {
public:
    std::vector<OSObject *> *items; size_t pos;
    OSObject *getNextObject() { return pos < items->size() ? (*items)[pos++] : nullptr; }
};

class IOMemoryDescriptor : public OSObject {
public:
    uint8_t *p; size_t n; bool own;
    static IOMemoryDescriptor *withAddress(void *a, size_t len, int) {
        auto d = new IOMemoryDescriptor;
        d->p = (uint8_t *)a; d->n = len;
        return d;
    }
    ~IOMemoryDescriptor() { if (own) ::free(p); }
    IOReturn prepare(int) { return kIOReturnSuccess; }
    IOReturn complete(int) { return kIOReturnSuccess; }
    size_t getLength() { return n; }
    void *getBytesNoCopy() { return p; }
};
#define kernel_task 0
enum { kIODirectionIn = 1, kIODirectionOut = 2 };
class IOBufferMemoryDescriptor : public IOMemoryDescriptor {
public:
    static IOBufferMemoryDescriptor *inTaskWithOptions(int, int, size_t len) {
        auto d = new IOBufferMemoryDescriptor;
        d->p = (uint8_t *)malloc(len); d->n = len; d->own = true;
        return d;
    }
};

// ---- USB
struct IOService : OSObject {};
extern int gIOServicePlane;
struct EndpointDescriptor { uint8_t address, type; };
namespace StandardUSB {
struct DeviceRequest { uint8_t bmRequestType, bRequest; uint16_t wValue, wIndex, wLength; };
struct DeviceDescriptor { uint8_t bNumConfigurations; };
struct ConfigurationDescriptor { uint8_t bConfigurationValue; };
struct InterfaceDescriptor { uint8_t bInterfaceNumber; std::vector<EndpointDescriptor> eps; };
static inline const EndpointDescriptor *getNextEndpointDescriptor(const ConfigurationDescriptor *, const InterfaceDescriptor *i, const EndpointDescriptor *e) {
    size_t n = e ? (size_t)(e - i->eps.data()) + 1 : 0;
    return n < i->eps.size() ? &i->eps[n] : nullptr;
}
static inline uint8_t getEndpointDirection(const EndpointDescriptor *e) { return e->address >> 7; }
static inline uint8_t getEndpointType(const EndpointDescriptor *e) { return e->type; }
static inline uint8_t getEndpointAddress(const EndpointDescriptor *e) { return e->address; }
}
enum { kUSBOut = 0, kUSBIn = 1, kUSBBulk = 2, kUSBInterrupt = 3 };
enum { kRequestDirectionOut, kRequestTypeClass, kRequestRecipientDevice };
static inline uint8_t makeDeviceRequestbmRequestType(int, int, int) { return 0x20; }

struct IOUSBHostCompletion {
    void (*action)(void *, void *, IOReturn, uint32_t);
    void *owner, *parameter;
};
struct IOUSBHostIOSource : OSObject { enum { kAbortAsynchronous = 0, kAbortSynchronous = 1 }; };

// What the test's controller implements
struct ChipPort {
    virtual ~ChipPort() {}
    virtual void control(const uint8_t *cmd, size_t n) = 0;
    virtual void bulkOut(const uint8_t *cmd, size_t n) = 0;
    // the next event of the endpoint; false when there is none
    virtual bool read(bool interrupt, std::vector<uint8_t> &event, IOReturn &status) = 0;
};
extern ChipPort *g_chip;

// The pending interrupt transfer. An asynchronous abort leaves it to complete later: g_lateCompletions counts the
// ones still pending when the pipe goes away, which would run on a freed owner.
extern int g_lateCompletions;
class IOUSBHostPipe : public IOUSBHostIOSource {
    bool pending;
public:
    uint8_t address;
    IOReturn io(IOMemoryDescriptor *d, uint32_t len, uint32_t &actual, uint32_t) {
        if (!(address & 0x80)) { g_chip->bulkOut(d->p, len); actual = len; return kIOReturnSuccess; }
        std::vector<uint8_t> ev;
        IOReturn status = kIOReturnSuccess;
        if (!g_chip->read(false, ev, status)) return kIOReturnTimeout;
        memcpy(d->p, ev.data(), actual = (uint32_t)ev.size());
        return status;
    }
    IOReturn io(IOMemoryDescriptor *d, uint32_t, IOUSBHostCompletion *c, uint32_t) {
        if (pending) abort_("transfer started while another one is pending");
        std::vector<uint8_t> ev;
        IOReturn status = kIOReturnSuccess;
        if (!g_chip->read(true, ev, status)) { pending = true; return kIOReturnSuccess; }
        memcpy(d->p, ev.data(), ev.size());
        c->action(c->owner, c->parameter, status, (uint32_t)ev.size());
        return kIOReturnSuccess;
    }
    IOReturn abort(IOOptionBits options = kAbortAsynchronous) {
        if (pending && !(options & kAbortSynchronous)) g_lateCompletions++;
        pending = false;
        return kIOReturnSuccess;
    }
    IOReturn clearStall(bool) { return kIOReturnSuccess; }
    static void abort_(const char *why) { fprintf(stderr, "%s\n", why); ::abort(); }
};

class IOUSBHostInterface : public OSObject {
public:
    StandardUSB::InterfaceDescriptor desc;
    StandardUSB::ConfigurationDescriptor config;
    IOService *owner;
    bool open(IOService *c) { owner = c; return true; }
    bool isOpen(IOService *c) { return owner == c; }
    void close(IOService *) { owner = nullptr; }
    const StandardUSB::InterfaceDescriptor *getInterfaceDescriptor() { return &desc; }
    const StandardUSB::ConfigurationDescriptor *getConfigurationDescriptor() { return &config; }
    IOUSBHostPipe *copyPipe(uint8_t address) { auto p = new IOUSBHostPipe; p->address = address; return p; }
    IOReturn deviceRequest(StandardUSB::DeviceRequest &r, void *data, uint32_t &n, uint32_t) {
        g_chip->control((const uint8_t *)data, n = r.wLength);
        return kIOReturnSuccess;
    }
};
class IOUSBHostDevice : public IOService {
public:
    StandardUSB::DeviceDescriptor desc {1};
    StandardUSB::ConfigurationDescriptor config {1};
    std::vector<OSObject *> children;
    const StandardUSB::DeviceDescriptor *getDeviceDescriptor() { return &desc; }
    const StandardUSB::ConfigurationDescriptor *getConfigurationDescriptor(uint8_t) { return &config; }
    IOReturn setConfiguration(uint8_t) { return kIOReturnSuccess; }
    OSIterator *getChildIterator(int) { auto i = new OSIterator; i->items = &children; return i; }
    const char *stringFromReturn(IOReturn) { return "IOReturn"; }
};
