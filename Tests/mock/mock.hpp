//
//  mock.hpp
//  Just enough of IOKit, IOUSBHostFamily and Lilu to run IntelBTIdle.cpp in a host process. What the tests depend on
//  behaves as in the kernel:
//    - IOUSBHostInterface::open/close take the interface's recursive work loop gate, then the arbitration lock
//    - thread_call_free may be called from inside the call itself (XNU thread_call.c)
//    - routeMultiple reports failure only through its return value (Lilu clears the error itself)
//  One second of the driver's time is kSecondUs of real time.
//
#pragma once
#include <atomic>
#include <chrono>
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

constexpr uint64_t kSecondUs = 4000;

typedef int32_t SInt32; typedef uint32_t UInt32; typedef uint32_t IOOptionBits; typedef int IOReturn;
typedef uint64_t mach_vm_address_t;
constexpr IOReturn kIOReturnSuccess = 0, kIOReturnNotOpen = 0x2cd, kIOReturnUnsupported = 0x2c7;
constexpr UInt32 kIOMessageServiceIsRequestingClose = 0x140;
constexpr IOOptionBits kIOServiceSeize = 1;
inline size_t mockStrlcpy(char *d, const char *s, size_t n) { return size_t(snprintf(d, n, "%s", s)); }
#define strlcpy mockStrlcpy
template <typename T> T min(T a, T b) { return a < b ? a : b; }

// Locks
struct IOLock { std::mutex m; };
inline IOLock *IOLockAlloc() { return new IOLock; }
inline void IOLockFree(IOLock *l) { delete l; }
inline void IOLockLock(IOLock *l) { l->m.lock(); }
inline void IOLockUnlock(IOLock *l) { l->m.unlock(); }

// libkern
struct OSMetaClass { const char *name; const char *getClassName() const { return name; } };
struct OSObject {
    std::atomic<int> refs {1};
    virtual ~OSObject() {}
    virtual void free() { delete this; }
    void retain() { refs++; }
    void release() { if (--refs == 0) free(); }
    const OSMetaClass *getMetaClass() const { static OSMetaClass m {"MockClient"}; return &m; }
};
#define OSDynamicCast(type, inst) dynamic_cast<type *>(inst)
#define OSSafeReleaseNULL(x) do { if (x) { (x)->release(); (x) = nullptr; } } while (0)
#define OSDeclareDefaultStructors(c)
#define OSDefineMetaClassAndStructors(c, p)
struct OSBoolean : OSObject { bool v; explicit OSBoolean(bool v) : v(v) {} bool isTrue() const { return v; } };
inline OSBoolean *const kOSBooleanTrue = new OSBoolean(true);
inline OSBoolean *const kOSBooleanFalse = new OSBoolean(false);
struct OSNumber : OSObject {
    unsigned long long v {0};
    static OSNumber *withNumber(unsigned long long v, unsigned bits) { auto n = new OSNumber; n->v = bits == 32 ? uint32_t(v) : v; return n; }
};
struct OSString : OSObject {
    std::string s;
    static OSString *withCString(const char *c) { auto o = new OSString; o->s = c; return o; }
    unsigned getLength() const { return unsigned(s.size()); }
    const char *getCStringNoCopy() const { return s.c_str(); }
};
struct OSDictionary : OSObject {
    std::map<std::string, OSObject *> m;
    ~OSDictionary() { for (auto &e : m) e.second->release(); }
    static OSDictionary *withCapacity(unsigned) { return new OSDictionary; }
    void setObject(const char *k, OSObject *o) { o->retain(); m[k] = o; }
};
struct OSIterator : OSObject {
    std::vector<OSObject *> v; size_t i {0};
    ~OSIterator() { for (auto o : v) o->release(); }
    OSObject *getNextObject() { return i < v.size() ? v[i++] : nullptr; }
};

// Work loop: a recursive gate
struct IOWorkLoop {
    typedef IOReturn (*Action)(OSObject *, void *, void *, void *, void *);
    std::recursive_mutex gate;
    void retain() {}
    void release() {}
    IOReturn runAction(Action a, OSObject *t, void *p0 = nullptr, void *p1 = nullptr, void *p2 = nullptr, void *p3 = nullptr) {
        std::lock_guard<std::recursive_mutex> g(gate);
        return a(t, p0, p1, p2, p3);
    }
};

struct IORegistryPlane {};
inline const IORegistryPlane *gIOServicePlane = new IORegistryPlane;

struct IOService : OSObject {
    std::mutex propertyLock;
    std::map<std::string, OSObject *> properties;
    std::vector<IOService *> children;
    std::recursive_mutex arbitration;
    IOService *owner {nullptr}, *provider {nullptr};
    std::string name {"client"};
    std::function<void()> onGetName;

    ~IOService() { for (auto &p : properties) p.second->release(); }
    static IOService *getResourceService() { static IOService *r = new IOService; return r; }
    virtual IOService *probe(IOService *, SInt32 *) { return this; }
    virtual bool start(IOService *p) { provider = p; return true; }
    virtual void stop(IOService *) {}
    virtual bool willTerminate(IOService *, IOOptionBits) { return true; }
    virtual IOReturn message(UInt32, IOService *, void *) { return kIOReturnUnsupported; }
    virtual IOWorkLoop *getWorkLoop() const { return nullptr; }
    IOService *getProvider() const { return provider; }
    const char *getName() { if (onGetName) onGetName(); return name.c_str(); }
    void setName(const char *n) { name = n; }
    OSIterator *getChildIterator(const IORegistryPlane *) {
        auto it = new OSIterator;
        std::lock_guard<std::mutex> g(propertyLock);
        for (auto c : children) { c->retain(); it->v.push_back(c); }
        return it;
    }
    void setProperty(const char *k, OSObject *o) {
        o->retain();
        std::lock_guard<std::mutex> g(propertyLock);
        auto &slot = properties[k];
        if (slot) slot->release();
        slot = o;
    }
    void setProperty(const char *k, unsigned long long v, unsigned bits) { auto n = OSNumber::withNumber(v, bits); setProperty(k, n); n->release(); }
    OSObject *getProperty(const char *k) { std::lock_guard<std::mutex> g(propertyLock); auto i = properties.find(k); return i == properties.end() ? nullptr : i->second; }
    virtual void close(IOService *, IOOptionBits = 0) {}
    virtual bool isOpen(const IOService *c = nullptr) {
        std::lock_guard<std::recursive_mutex> g(arbitration);
        return c ? owner == c : owner != nullptr;
    }
};

// USB
struct EndpointDescriptor { uint8_t bmAttributes; };
constexpr uint8_t kEndpointDescriptorTransferType = 3, kEndpointDescriptorTransferTypeInterrupt = 3;
namespace StandardUSB {
struct DeviceDescriptor { uint8_t bDeviceClass; uint16_t idVendor, idProduct; };
struct InterfaceDescriptor { uint8_t bInterfaceNumber; };
}
struct IOUSBHostDevice : IOService {
    StandardUSB::DeviceDescriptor d {0xE0, 0x8087, 0x0032};
    const StandardUSB::DeviceDescriptor *getDeviceDescriptor() { return &d; }
};
struct IOUSBHostPipe : IOService {
    EndpointDescriptor e {3}; std::atomic<uint32_t> policy {0};
    const EndpointDescriptor *getEndpointDescriptor() { return &e; }
    IOReturn setIdlePolicy(uint32_t v) { policy = v; return kIOReturnSuccess; }
    uint32_t getIdlePolicy() { return policy; }
};
struct IOUSBHostInterface : IOService {
    IOWorkLoop workLoop;
    StandardUSB::InterfaceDescriptor d {0};
    std::atomic<uint32_t> policy {0};
    std::atomic<int> refuse {0};        // that many opens fail
    std::atomic<uint32_t> openDelayUs {0};
    static inline bool (*openRoute)(void *, IOService *, IOOptionBits, void *) = nullptr;
    static inline void (*closeRoute)(void *, IOService *, IOOptionBits) = nullptr;
    static inline void *(*pipeRoute)(void *, uint8_t) = nullptr;

    const StandardUSB::InterfaceDescriptor *getInterfaceDescriptor() { return &d; }
    IOWorkLoop *getWorkLoop() const override { return const_cast<IOWorkLoop *>(&workLoop); }
    IOReturn setIdlePolicy(uint32_t v) { std::lock_guard<std::recursive_mutex> g(workLoop.gate); policy = v; return kIOReturnSuccess; }
    uint32_t getIdlePolicy() { std::lock_guard<std::recursive_mutex> g(workLoop.gate); return policy; }
    static bool originalOpen(void *that, IOService *client, IOOptionBits options, void *) {
        auto self = static_cast<IOUSBHostInterface *>(static_cast<IOService *>(that));
        std::lock_guard<std::recursive_mutex> g(self->workLoop.gate);
        if (self->openDelayUs) std::this_thread::sleep_for(std::chrono::microseconds(self->openDelayUs));
        std::lock_guard<std::recursive_mutex> a(self->arbitration);
        if (self->refuse > 0) { self->refuse--; return false; }
        if (self->owner && (options & kIOServiceSeize))
            self->owner->message(kIOMessageServiceIsRequestingClose, self, nullptr);
        if (self->owner) return false;
        self->owner = client;
        return true;
    }
    static void originalClose(void *that, IOService *client, IOOptionBits) {
        auto self = static_cast<IOUSBHostInterface *>(static_cast<IOService *>(that));
        std::lock_guard<std::recursive_mutex> g(self->workLoop.gate);
        std::lock_guard<std::recursive_mutex> a(self->arbitration);
        if (self->owner == client) self->owner = nullptr;
    }
    bool open(IOService *c, IOOptionBits o = 0, void *arg = nullptr) { return openRoute ? openRoute(static_cast<IOService *>(this), c, o, arg) : originalOpen(static_cast<IOService *>(this), c, o, arg); }
    void close(IOService *c, IOOptionBits o = 0) override { closeRoute ? closeRoute(static_cast<IOService *>(this), c, o) : originalClose(static_cast<IOService *>(this), c, o); }
};

// thread_call
typedef void *thread_call_param_t;
struct ThreadCall {
    void (*func)(void *, void *); void *arg;
    std::mutex m; std::condition_variable cv;
    bool pending {false}, dead {false}, freedInside {false}; uint64_t deadline {0};
    int running {0};
    std::thread timer;
};
typedef ThreadCall *thread_call_t;
constexpr uint32_t kSecondScale = 1;
inline uint64_t mockNow() { return uint64_t(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count()); }
inline void clock_interval_to_deadline(uint32_t n, uint32_t, uint64_t *out) { *out = mockNow() + n * kSecondUs; }
inline thread_call_t thread_call_allocate(void (*f)(void *, void *), void *arg) {
    auto c = new ThreadCall; c->func = f; c->arg = arg;
    c->timer = std::thread([c] {
        std::unique_lock<std::mutex> l(c->m);
        while (!c->dead) {
            if (!c->pending) { c->cv.wait_for(l, std::chrono::milliseconds(1)); continue; }
            uint64_t now = mockNow();
            if (now < c->deadline) { c->cv.wait_for(l, std::chrono::microseconds(min<uint64_t>(c->deadline - now, 1000))); continue; }
            c->pending = false; c->running++;
            l.unlock(); c->func(c->arg, nullptr); l.lock();
            c->running--; c->cv.notify_all();
        }
        bool own = c->freedInside;
        l.unlock();
        if (own) delete c;
    });
    return c;
}
inline bool thread_call_enter_delayed(thread_call_t c, uint64_t deadline) {
    std::lock_guard<std::mutex> l(c->m); bool was = c->pending; c->pending = true; c->deadline = deadline; c->cv.notify_all(); return was;
}
inline bool thread_call_cancel(thread_call_t c) {
    std::lock_guard<std::mutex> l(c->m); bool was = c->pending; c->pending = false; return was;
}
inline void thread_call_free(thread_call_t c) {
    bool inside = std::this_thread::get_id() == c->timer.get_id();
    if (inside) c->timer.detach();
    { std::lock_guard<std::mutex> l(c->m); c->dead = true; c->freedInside = inside; c->cv.notify_all(); }
    if (inside) return;
    c->timer.join(); delete c;
}

// Lilu
#define xStringify2(x) #x
#define xStringify(x) xStringify2(x)
#define arrsize(a) (sizeof(a) / sizeof(*(a)))
#define SYSLOG(...) do {} while (0)
#define DBGLOG(...) do {} while (0)
inline std::set<std::string> mockBootArgs, mockMissingSymbols;
inline bool checkKernelArgument(const char *n) { return mockBootArgs.count(n) != 0; }
inline bool PE_parse_boot_argn(const char *, void *, int) { return false; }
template <typename T> T FunctionCast(T, mach_vm_address_t a) { return reinterpret_cast<T>(a); }
struct KernelPatcher {
    enum class Error { NoError, NoSymbolFound };
    struct KextInfo { const char *id; const char **paths; size_t n; bool sys[6]; bool user[1]; size_t loadIndex; static constexpr size_t Unloaded = 0; };
    struct RouteRequest { const char *symbol; void *to; mach_vm_address_t &org; RouteRequest(const char *s, void *t, mach_vm_address_t &o) : symbol(s), to(t), org(o) {} };
    Error getError() { return Error::NoError; }
    void clearError() {}
    bool routeMultiple(size_t, RouteRequest *r, size_t, mach_vm_address_t, size_t) {
        if (mockMissingSymbols.count(r->symbol)) return false;
        std::string s = r->symbol;
        if (s.find("4open") != s.npos) { r->org = mach_vm_address_t(&IOUSBHostInterface::originalOpen); IOUSBHostInterface::openRoute = reinterpret_cast<decltype(IOUSBHostInterface::openRoute)>(r->to); }
        else if (s.find("5close") != s.npos) { r->org = mach_vm_address_t(&IOUSBHostInterface::originalClose); IOUSBHostInterface::closeRoute = reinterpret_cast<decltype(IOUSBHostInterface::closeRoute)>(r->to); }
        return true;
    }
};
struct LiluMock {
    std::function<void()> load;
    void onKextLoadForce(KernelPatcher::KextInfo *, size_t, void (*cb)(void *, KernelPatcher &, size_t, mach_vm_address_t, size_t), void *user) {
        load = [cb, user] { static KernelPatcher p; cb(user, p, 0, 0, 0); };
    }
};
inline LiluMock lilu;
