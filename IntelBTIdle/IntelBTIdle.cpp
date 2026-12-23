//
//  IntelBTIdle.cpp
//  IntelBTIdle
//
//  USB idle suspend for Intel USB Bluetooth controllers, as a standalone Lilu plugin.
//
//  macOS never sets an idle policy on USB Bluetooth (real Macs use UART/PCIe Bluetooth), so the controller's USB port
//  never suspends. IntelBTIdle does two things for it:
//
//  1. Idle policy. It routes IOUSBHostInterface::copyPipe and, once IntelBluetoothFirmware has loaded the firmware,
//     sets an idle policy on the Bluetooth interfaces and on the HCI event (0x81) and ACL data (0x82) IN pipes of
//     interface 0. The controller wakes itself by remote wakeup. The logic is from IntelBTPatcher,
//     lshbluesky/IntelBluetoothFirmware PR #3 by rodgod-rr.
//
//  2. Interface holder (IntelBTIdleBTInterface). bluetoothd closes both Bluetooth interfaces when Bluetooth is turned
//     off, and IOUSBHostFamily ignores the idle policy of interfaces nobody has open. The holder opens them while they
//     are free and hands them over the moment anyone else opens them (routed IOUSBHostInterface::open). It notices
//     other clients closing them through the routed IOUSBHostInterface::close. -ibtidlenobtopen turns it off.
//
//  Cameras: USB cameras listed in Info.plist (IntelBTIdleCamera personalities, matched by idVendor/idProduct) get the
//  same idle policy on all of their interfaces whenever any of their pipes is opened, plus a pipe policy on their
//  interrupt IN pipes, so a pending status read doesn't keep them awake. IntelBTIdleCamera only marks the device and
//  never attaches. Isochronous (video) pipes never get a policy. -ibtidlenocam turns this off. Optionally, an entry
//  can also rename the camera (RenameCamera = true, ProductName = new name; off by default).
//
//  Boot-arg ibtidle=<ms>: idle timeout, default 2000. ibtidle=0 disables everything.
//
//  Diagnostics: the plugin publishes its state as the "IntelBTIdle" dictionary on IOResources.
//
//  Contributors: amane1234 (1.9.1 and 1.9.3 fixes, tests)
//
//  SPDX-License-Identifier: GPL-3.0-only
//

#define __ACIDANTHERA_MAC_SDK 2600
#include <Headers/kern_api.hpp>
#include <Headers/kern_util.hpp>

#include <kern/thread_call.h>

#include "IntelBTIdle.hpp"

static IntelBTIdlePlugin *callbackIBTIdle = nullptr;

// Same timeout as Linux btusb autosuspend. Much shorter values were reported to make the controller stop
// requesting remote wakeup after many suspend cycles (PR #3), so do not go far below this.
static uint32_t idleTimeoutMs = 2000;

// Camera idle policy (see header comment).
static bool cameraIdle = true;

// Interface holder: which IntelBTIdleBTInterface holds which interface.
static IOLock *btIfRegistryLock = nullptr;

// Set once init() has run with a non-zero timeout. Without it (Lilu did not start the plugin: -ibtidleoff, an
// unsupported macOS, -liluoff, ...) the IOKit personalities still match, so they must do nothing.
static bool pluginActive = false;

// Protects diag. A leaf lock: nothing else is ever taken while it is held.
static IOLock *diagLock = nullptr;

// Held while the diagnostics dictionary is built and set, so an older snapshot never replaces a newer one. Only
// diagLock and IOResources' own property lock are taken while it is held.
static IOLock *publishLock = nullptr;

#define VENDOR_USB_INTEL            0x8087
#define kUSBWirelessControllerClass 0xE0
#define kCameraMarkProperty         "IntelBTIdleCamera"

static const char *pathIOUSBHostFamily[] {
    "/System/Library/Extensions/IOUSBHostFamily.kext/Contents/MacOS/IOUSBHostFamily"
};

static KernelPatcher::KextInfo kextIOUSBHostFamily {
    "com.apple.iokit.IOUSBHostFamily",
    pathIOUSBHostFamily,
    arrsize(pathIOUSBHostFamily),
    {true, true},
    {},
    KernelPatcher::KextInfo::Unloaded
};

// ---------------------------------------------------------------------------------------------------------------
// Diagnostics, published on IOResources as one dictionary named "IntelBTIdle". Published only when something
// changes, never on every pipe open.
// ---------------------------------------------------------------------------------------------------------------

static struct {
    bool kextSeen {false};
    // Route errors: -1 not tried yet, 0 in place, 1 failed
    bool hookRouted {false};
    int routeError {-1};
    bool openHookRouted {false};
    int openRouteError {-1};
    bool closeHookRouted {false};
    int closeRouteError {-1};
    uint32_t policyApplied {0};
    uint32_t interfaceFoundZero {0}, pipeFoundZero {0};
    char lastResult[96] {"none"};
    uint32_t camDevicesMarked {0};
    uint32_t camRenamed {0};
    uint32_t camInterfacePolicySet {0};
    uint32_t camPipePolicySet {0};
    char camLastResult[96] {"none"};
    uint32_t btIfProbes {0};
    uint32_t btIfOpened {0};
    uint32_t btIfYielded {0};
    uint32_t btIfOtherOpens {0};
    uint32_t btIfOtherCloses {0};
    char btIfState[2][112] {{"not seen"}, {"not seen"}};
    char btIfLast[112] {"not matched"};
} diag;

// diag is written from copyPipe callers, the holders' thread calls and IOKit matching at the same time, so every
// access goes through diagLock. The lock may be missing before init() has run; nothing runs concurrently then.
class DiagGuard {
public:
    DiagGuard() { if (diagLock) IOLockLock(diagLock); }
    ~DiagGuard() { if (diagLock) IOLockUnlock(diagLock); }
    DiagGuard(const DiagGuard &) = delete;
    DiagGuard &operator=(const DiagGuard &) = delete;
};

// Formats into one of diag's string fields. Returns true if the text changed, so callers can skip republishing the
// dictionary when an operation keeps failing the same way.
template <size_t N>
static bool diagSet(char (&field)[N], const char *format, ...) __attribute__((format(printf, 2, 3)));

template <size_t N>
static bool diagSet(char (&field)[N], const char *format, ...)
{
    char text[N];
    va_list args;
    va_start(args, format);
    vsnprintf(text, sizeof(text), format, args);
    va_end(args);
    DiagGuard guard;
    if (strncmp(field, text, N) == 0)
        return false;
    strlcpy(field, text, N);
    return true;
}

static void diagInc(uint32_t &counter)
{
    DiagGuard guard;
    counter++;
}

// A route flag or error in diag; the holders read them on other threads than the one that sets them.
template <typename T>
static T diagGet(const T &field)
{
    DiagGuard guard;
    return field;
}

static void publishDiag()
{
    IOService *resources = IOService::getResourceService();
    OSDictionary *dict = OSDictionary::withCapacity(32);
    if (!resources || !dict) {
        OSSafeReleaseNULL(dict);
        return;
    }
    if (publishLock)
        IOLockLock(publishLock);
    // Build the dictionary from a consistent snapshot, but set it on IOResources outside diagLock.
    IOLock *heldLock = diagLock;
    if (heldLock)
        IOLockLock(heldLock);

    auto setNum = [dict](const char *key, unsigned long long value) {
        OSNumber *num = OSNumber::withNumber(value, 32);
        if (num) { dict->setObject(key, num); num->release(); }
    };
    auto setStr = [dict](const char *key, const char *value) {
        OSString *str = OSString::withCString(value);
        if (str) { dict->setObject(key, str); str->release(); }
    };
    auto setBool = [dict](const char *key, bool value) {
        dict->setObject(key, value ? kOSBooleanTrue : kOSBooleanFalse);
    };
    auto setErr = [&setNum](const char *key, int value) {
        setNum(key, static_cast<unsigned long long>(static_cast<long long>(value)));
    };

    setStr("Version", xStringify(MODULE_VERSION));
    setNum("IdleTimeoutMs", idleTimeoutMs);
    setBool("IOUSBHostFamilySeen", diag.kextSeen);
    setBool("HookRouted", diag.hookRouted);
    setErr("RouteError", diag.routeError);
    setBool("OpenHookRouted", diag.openHookRouted);
    setErr("OpenRouteError", diag.openRouteError);
    setBool("CloseHookRouted", diag.closeHookRouted);
    setErr("CloseRouteError", diag.closeRouteError);
    setNum("PolicyApplied", diag.policyApplied);
    setNum("InterfaceFoundZero", diag.interfaceFoundZero);
    setNum("PipeFoundZero", diag.pipeFoundZero);
    setStr("LastResult", diag.lastResult);
    setNum("CamDevicesMarked", diag.camDevicesMarked);
    setNum("CamRenamed", diag.camRenamed);
    setNum("CamInterfacePolicySet", diag.camInterfacePolicySet);
    setNum("CamPipePolicySet", diag.camPipePolicySet);
    setStr("CamLastResult", diag.camLastResult);
    setNum("BTInterfaceProbes", diag.btIfProbes);
    setNum("BTInterfacesOpened", diag.btIfOpened);
    setNum("BTInterfaceYielded", diag.btIfYielded);
    setNum("BTInterfaceOtherOpens", diag.btIfOtherOpens);
    setNum("BTInterfaceOtherCloses", diag.btIfOtherCloses);
    setStr("BTInterface0", diag.btIfState[0]);
    setStr("BTInterface1", diag.btIfState[1]);
    setStr("BTInterfaceLast", diag.btIfLast);
    if (heldLock)
        IOLockUnlock(heldLock);

    resources->setProperty("IntelBTIdle", dict);
    if (publishLock)
        IOLockUnlock(publishLock);
    dict->release();
}

// ---------------------------------------------------------------------------------------------------------------
// Camera
// ---------------------------------------------------------------------------------------------------------------

static bool cameraInterfacePolicy(IOUSBHostInterface *interface, const char *where)
{
    uint32_t before = interface->IOUSBHostInterface::getIdlePolicy();
    if (before == idleTimeoutMs)
        return false;
    IOReturn ret = interface->IOUSBHostInterface::setIdlePolicy(idleTimeoutMs);
    const StandardUSB::InterfaceDescriptor *descriptor = interface->getInterfaceDescriptor();
    bool changed = diagSet(diag.camLastResult, "%s: if %u policy %u -> %u ms: 0x%x", where,
                           descriptor ? descriptor->bInterfaceNumber : 0xFF, before, idleTimeoutMs, ret);
    if (ret == kIOReturnSuccess) {
        diagInc(diag.camInterfacePolicySet);
        interface->setProperty("IdlePolicyMs", idleTimeoutMs, 32);
        return true;
    }
    // A policy that keeps failing would otherwise rebuild the dictionary on every pipe open.
    return changed;
}

static void cameraPipeOpened(IOUSBHostInterface *interface, void *pipe, uint8_t address)
{
    bool changed = false;

    // Set the policy on every interface of the camera, not only the one whose pipe was opened. The video streaming
    // interface only opens pipes while video runs, so otherwise it keeps policy 0 (never idle) until the camera has
    // been used once.
    IOUSBHostDevice *device = OSDynamicCast(IOUSBHostDevice, interface->getProvider());
    OSIterator *children = device ? device->getChildIterator(gIOServicePlane) : nullptr;
    if (children) {
        OSObject *child;
        while ((child = children->getNextObject()) != nullptr) {
            IOUSBHostInterface *sibling = OSDynamicCast(IOUSBHostInterface, child);
            if (sibling)
                changed |= cameraInterfacePolicy(sibling, sibling == interface ? "pipe open" : "sibling");
        }
        children->release();
    } else {
        changed |= cameraInterfacePolicy(interface, "pipe open");
    }

    // Only interrupt IN pipes (the UVC status pipe) get a pipe policy: a read is always waiting there. Video pipes
    // are isochronous (never idled by IOUSBHostFamily anyway) or bulk, and are only busy while streaming.
    IOUSBHostPipe *hostPipe = static_cast<IOUSBHostPipe *>(pipe);
    const EndpointDescriptor *endpoint = hostPipe->getEndpointDescriptor();
    bool interruptIn = endpoint && (address & 0x80) &&
        (endpoint->bmAttributes & kEndpointDescriptorTransferType) == kEndpointDescriptorTransferTypeInterrupt;
    if (interruptIn) {
        uint32_t before = hostPipe->IOUSBHostPipe::getIdlePolicy();
        if (before != idleTimeoutMs) {
            IOReturn ret = hostPipe->IOUSBHostPipe::setIdlePolicy(idleTimeoutMs);
            changed |= diagSet(diag.camLastResult, "pipe 0x%02x policy %u -> %u ms: 0x%x", address, before,
                               idleTimeoutMs, ret);
            if (ret == kIOReturnSuccess) {
                diagInc(diag.camPipePolicySet);
                changed = true;
            }
        }
    }

    if (changed)
        publishDiag();
}

// Matched through the IntelBTIdleCamera personalities in Info.plist (idVendor + idProduct, own match category). It
// only marks the device for the copyPipe hook and never attaches, so it doesn't compete with Apple's drivers.
OSDefineMetaClassAndStructors(IntelBTIdleCamera, IOService)

IOService *IntelBTIdleCamera::probe(IOService *provider, SInt32 *score)
{
    IOUSBHostDevice *device = OSDynamicCast(IOUSBHostDevice, provider);
    if (!device || !pluginActive)
        return nullptr;
    const StandardUSB::DeviceDescriptor *descriptor = device->getDeviceDescriptor();
    unsigned vendor = descriptor ? descriptor->idVendor : 0, product = descriptor ? descriptor->idProduct : 0;

    // Optional rename. This object's properties are its Info.plist entry: RenameCamera (bool, default false) turns it
    // on, ProductName is the new name. Only the registry name and the product-name properties change; the IDs and the
    // camera's own string descriptor stay as they are. Independent of -ibtidlenocam.
    OSBoolean *rename = OSDynamicCast(OSBoolean, getProperty("RenameCamera"));
    OSString *name = OSDynamicCast(OSString, getProperty("ProductName"));
    bool renamed = false, changed = false;
    if (rename && rename->isTrue() && name && name->getLength() > 0 && !device->getProperty("IntelBTIdleRenamed")) {
        const char *old = device->getName();
        char oldName[48];
        strlcpy(oldName, old ? old : "?", sizeof(oldName));
        device->setProperty("USB Product Name", name);
        device->setProperty("kUSBProductString", name);
        device->setName(name->getCStringNoCopy());
        device->setProperty("IntelBTIdleRenamed", kOSBooleanTrue);
        diagInc(diag.camRenamed);
        diagSet(diag.camLastResult, "renamed %04x:%04x \"%s\" -> \"%s\"", vendor, product, oldName,
                name->getCStringNoCopy());
        renamed = changed = true;
    }

    if (cameraIdle && !device->getProperty(kCameraMarkProperty)) {
        device->setProperty(kCameraMarkProperty, kOSBooleanTrue);
        diagInc(diag.camDevicesMarked);
        if (!renamed)
            diagSet(diag.camLastResult, "marked camera %04x:%04x", vendor, product);
        changed = true;
    }
    if (changed)
        publishDiag();
    return nullptr;
}

// ---------------------------------------------------------------------------------------------------------------
// Plugin start and routes
// ---------------------------------------------------------------------------------------------------------------

void IntelBTIdlePlugin::init()
{
    callbackIBTIdle = this;
    diagLock = IOLockAlloc();
    publishLock = IOLockAlloc();
    PE_parse_boot_argn("ibtidle", &idleTimeoutMs, sizeof(idleTimeoutMs));
    SYSLOG(DRV_NAME, "%s starting, idle timeout %u ms", xStringify(MODULE_VERSION), idleTimeoutMs);
    if (idleTimeoutMs == 0) {
        diagSet(diag.lastResult, "disabled by ibtidle=0");
        diagSet(diag.btIfLast, "disabled by ibtidle=0");
        publishDiag();
        return;
    }

    if (checkKernelArgument("-ibtidlenocam")) {
        cameraIdle = false;
        diagSet(diag.camLastResult, "disabled by -ibtidlenocam");
    }
    btIfRegistryLock = IOLockAlloc();
    if (!btIfRegistryLock)
        SYSLOG(DRV_NAME, "failed to allocate the holder registry lock, interface holder disabled");
    pluginActive = true;

    publishDiag();
    lilu.onKextLoadForce(&kextIOUSBHostFamily, 1,
    [](void *user, KernelPatcher &patcher, size_t index, mach_vm_address_t address, size_t size) {
        static_cast<IntelBTIdlePlugin *>(user)->processKext(patcher, index, address, size);
    }, this);
}

void IntelBTIdlePlugin::processKext(KernelPatcher &patcher, size_t index, mach_vm_address_t address, size_t size)
{
    if (kextIOUSBHostFamily.loadIndex != index)
        return;

    {
        DiagGuard guard;
        diag.kextSeen = true;
    }

    // Each route is requested separately, so a symbol missing on some macOS version only disables its own feature.
    // Only the return value tells whether a route is in place: routeMultiple logs and clears the patcher's error itself.
    auto route = [&](const char *symbol, void *replacement, mach_vm_address_t &original, bool &routed, int &error) {
        KernelPatcher::RouteRequest request {symbol, replacement, original};
        patcher.clearError();
        bool ok = patcher.routeMultiple(index, &request, 1, address, size);
        patcher.clearError();
        {
            DiagGuard guard;
            routed = ok;
            error = ok ? 0 : 1;
        }
        SYSLOG(DRV_NAME, "%s %s", ok ? "routed" : "failed to route", symbol);
    };

    route("__ZN18IOUSBHostInterface8copyPipeEh", reinterpret_cast<void *>(newCopyPipe), orgCopyPipe,
          diag.hookRouted, diag.routeError);
    // The interface holder only runs when the open route is in place (without it, holding an interface would lock
    // bluetoothd out). The close route is optional: without it the holder checks every 5 s instead of waiting to be
    // told.
    route("__ZN18IOUSBHostInterface4openEP9IOServicejPv", reinterpret_cast<void *>(newInterfaceOpen),
          orgInterfaceOpen, diag.openHookRouted, diag.openRouteError);
    route("__ZN18IOUSBHostInterface5closeEP9IOServicej", reinterpret_cast<void *>(newInterfaceClose),
          orgInterfaceClose, diag.closeHookRouted, diag.closeRouteError);
    publishDiag();
}

void *IntelBTIdlePlugin::newCopyPipe(void *that, uint8_t address)
{
    void *pipe = FunctionCast(newCopyPipe, callbackIBTIdle->orgCopyPipe)(that, address);
    if (pipe)
        enableIdlePolicy(static_cast<IOService *>(that), pipe, address);
    return pipe;
}

void IntelBTIdlePlugin::enableIdlePolicy(IOService *service, void *pipe, uint8_t address)
{
    IOUSBHostInterface *interface = OSDynamicCast(IOUSBHostInterface, service);
    IOUSBHostDevice *device = interface ? OSDynamicCast(IOUSBHostDevice, interface->getProvider()) : nullptr;
    if (!device)
        return;

    const StandardUSB::DeviceDescriptor *deviceDescriptor = device->getDeviceDescriptor();
    if (!deviceDescriptor)
        return;
    if (cameraIdle && device->getProperty(kCameraMarkProperty)) {
        cameraPipeOpened(interface, pipe, address);
        return;
    }
    if (deviceDescriptor->idVendor != VENDOR_USB_INTEL || deviceDescriptor->bDeviceClass != kUSBWirelessControllerClass)
        return;

    // IntelBluetoothFirmware also takes pipes while it downloads the firmware, and sets FirmwareLoaded on the
    // device when it is done. Only the Bluetooth stack's pipes (opened after that) get the policy.
    OSBoolean *loaded = OSDynamicCast(OSBoolean, device->getProperty("FirmwareLoaded"));
    if (!loaded || !loaded->isTrue())
        return;

    const StandardUSB::InterfaceDescriptor *interfaceDescriptor = interface->getInterfaceDescriptor();
    unsigned interfaceNumber = interfaceDescriptor ? interfaceDescriptor->bInterfaceNumber : 0xFF;

    // The interface policy lets the device suspend when no IO is pending. The HCI event (0x81) and ACL data (0x82)
    // IN pipes of interface 0 always have a read pending, so they need their own policy too, or the device never
    // idles. The device resumes by itself (remote wakeup) when the controller has data.
    // The Bluetooth stack opens pipes very often, so only set a policy when it is not already in place: re-setting
    // it on every open could restart the idle timer.
    uint32_t interfaceBefore = interface->IOUSBHostInterface::getIdlePolicy();
    bool setInterface = interfaceBefore != idleTimeoutMs;
    IOReturn interfaceRet = kIOReturnSuccess;
    if (setInterface) {
        if (interfaceBefore == 0)
            diagInc(diag.interfaceFoundZero);
        interfaceRet = interface->IOUSBHostInterface::setIdlePolicy(idleTimeoutMs);
        if (interfaceRet == kIOReturnSuccess)
            interface->setProperty("IdlePolicyMs", idleTimeoutMs, 32);
    }

    bool pipePolicy = (address == 0x81 || address == 0x82) && interfaceNumber == 0;
    bool setPipe = false;
    IOReturn pipeRet = kIOReturnSuccess;
    if (pipePolicy) {
        IOUSBHostPipe *hostPipe = static_cast<IOUSBHostPipe *>(pipe);
        uint32_t pipeBefore = hostPipe->IOUSBHostPipe::getIdlePolicy();
        setPipe = pipeBefore != idleTimeoutMs;
        if (setPipe) {
            if (pipeBefore == 0)
                diagInc(diag.pipeFoundZero);
            pipeRet = hostPipe->IOUSBHostPipe::setIdlePolicy(idleTimeoutMs);
        }
    }

    if (!setInterface && !setPipe)
        return;

    bool changed = diagSet(diag.lastResult, "if %u: %s 0x%x, pipe 0x%02x: %s 0x%x", interfaceNumber,
                           setInterface ? "set" : "kept", interfaceRet, address,
                           setPipe ? "set" : (pipePolicy ? "kept" : "n/a"), pipeRet);
    DBGLOG(DRV_NAME, "idle policy %u ms: if %u 0x%x, pipe 0x%02x 0x%x", idleTimeoutMs, interfaceNumber, interfaceRet,
           address, pipeRet);
    if (interfaceRet == kIOReturnSuccess && pipeRet == kIOReturnSuccess) {
        diagInc(diag.policyApplied);
        changed = true;
    }
    // The Bluetooth stack opens pipes very often: a policy that keeps failing the same way is published once.
    if (changed)
        publishDiag();
}

// ---------------------------------------------------------------------------------------------------------------
// Bluetooth interface holder with handover
// ---------------------------------------------------------------------------------------------------------------
//
// bluetoothd opens both Bluetooth interfaces itself (AppleUSBHostInterfaceUserClient) while Bluetooth is on, and closes
// them when Bluetooth is turned off. With nobody holding the interfaces, IOUSBHostFamily ignores their idle policy and
// the device never suspends. This driver opens an interface only while nobody else has it, so the idle policy counts
// with Bluetooth off. IOUSBHostInterface::open is routed: when any other client opens an interface this driver holds,
// the driver closes it first, so the other client's open succeeds (1.6.x lacked this and broke bluetoothd).
// IOUSBHostInterface::close is routed too: when another client closes an interface, the driver checks it again a few
// seconds later instead of polling.

static struct { IOUSBHostInterface *iface; IntelBTIdleBTInterface *drv; } btIfRegistry[8] {};

// Returns false if there is no free slot. The caller must then never open the interface: without a registry entry
// the open route can't find it, and bluetoothd's open would fail.
static bool btIfRegister(IOUSBHostInterface *iface, IntelBTIdleBTInterface *drv)
{
    if (!btIfRegistryLock)
        return false;
    bool registered = false;
    IOLockLock(btIfRegistryLock);
    for (auto &entry : btIfRegistry) {
        if (!entry.iface) {
            entry.iface = iface;
            entry.drv = drv;
            registered = true;
            break;
        }
    }
    IOLockUnlock(btIfRegistryLock);
    return registered;
}

static void btIfUnregister(IntelBTIdleBTInterface *drv)
{
    if (!btIfRegistryLock)
        return;
    IOLockLock(btIfRegistryLock);
    for (auto &entry : btIfRegistry) {
        if (entry.drv == drv) {
            entry.iface = nullptr;
            entry.drv = nullptr;
        }
    }
    IOLockUnlock(btIfRegistryLock);
}

// The holder registered for iface, retained, unless it is the client itself. nullptr if none.
static IntelBTIdleBTInterface *btIfLookup(IOUSBHostInterface *iface, IOService *client)
{
    if (!btIfRegistryLock)
        return nullptr;
    IntelBTIdleBTInterface *drv = nullptr;
    IOLockLock(btIfRegistryLock);
    for (auto &entry : btIfRegistry) {
        if (entry.iface == iface) {
            drv = entry.drv;
            break;
        }
    }
    if (drv == client)
        drv = nullptr;
    if (drv)
        drv->retain();
    IOLockUnlock(btIfRegistryLock);
    return drv;
}

static void btIfLog(IOUSBHostInterface *interface, const char *what, IOReturn ret = kIOReturnSuccess)
{
    const StandardUSB::InterfaceDescriptor *descriptor = interface ? interface->getInterfaceDescriptor() : nullptr;
    diagSet(diag.btIfLast, "if %u: %s (0x%x)", descriptor ? descriptor->bInterfaceNumber : 0xFF, what, ret);
    publishDiag();
}

bool IntelBTIdlePlugin::newInterfaceOpen(void *that, IOService *forClient, IOOptionBits options, void *arg)
{
    auto original = FunctionCast(newInterfaceOpen, callbackIBTIdle->orgInterfaceOpen);
    return IntelBTIdleBTInterface::openForClient(original, static_cast<IOUSBHostInterface *>(that), forClient, options,
                                                 arg);
}

void IntelBTIdlePlugin::newInterfaceClose(void *that, IOService *forClient, IOOptionBits options)
{
    FunctionCast(newInterfaceClose, callbackIBTIdle->orgInterfaceClose)(that, forClient, options);
    IntelBTIdleBTInterface::otherClosed(static_cast<IOUSBHostInterface *>(that), forClient);
}

bool IntelBTIdleBTInterface::openForClient(OpenFunction original, IOUSBHostInterface *iface, IOService *client,
                                           IOOptionBits options, void *arg)
{
    IntelBTIdleBTInterface *drv = btIfLookup(iface, client);
    if (!drv)
        return original(iface, client, options, arg);

    diagInc(diag.btIfOtherOpens);
    // From here on openIfFree() doesn't open. One that got past that check before is either waiting for the gate or
    // done: closeIfHeld() waits for the gate too, so it sees the result.
    __atomic_fetch_add(&drv->clientOpens, 1U, __ATOMIC_SEQ_CST);
    bool yielded = drv->closeIfHeld();
    bool opened = original(iface, client, options, arg);
    if (!opened && drv->closeIfHeld()) {
        // This driver got in between after all (an interface whose open doesn't use the gate closeIfHeld() takes)
        yielded = true;
        opened = original(iface, client, options, arg);
    }
    __atomic_store_n(&drv->freePolls, 0U, __ATOMIC_SEQ_CST);
    __atomic_fetch_sub(&drv->clientOpens, 1U, __ATOMIC_SEQ_CST);

    if (yielded) {
        diagInc(diag.btIfYielded);
        char what[96];
        const char *cls = client && client->getMetaClass() ? client->getMetaClass()->getClassName() : "?";
        snprintf(what, sizeof(what), "%s %s", opened ? "handed over to" : "given up, but not opened by", cls);
        btIfLog(iface, what);
        drv->publishState("handed over");
    } else {
        publishDiag();
    }
    // Look again soon: to publish who has it, and to take it back if the client's open failed.
    drv->schedule(kConfirmSeconds);
    drv->release();
    return opened;
}

void IntelBTIdleBTInterface::otherClosed(IOUSBHostInterface *iface, IOService *client)
{
    IntelBTIdleBTInterface *drv = btIfLookup(iface, client);
    if (drv) {
        // Only schedules a check: never opens here, since this runs inside someone else's close.
        diagInc(diag.btIfOtherCloses);
        drv->schedule(kConfirmSeconds);
        drv->release();
    }
}

OSDefineMetaClassAndStructors(IntelBTIdleBTInterface, IOService)

// The client that has the interface open, as "name (class)".
static void interfaceOwner(IOUSBHostInterface *interface, char *out, size_t outSize)
{
    snprintf(out, outSize, "someone");
    OSIterator *children = interface->getChildIterator(gIOServicePlane);
    if (!children)
        return;
    OSObject *child;
    while ((child = children->getNextObject()) != nullptr) {
        IOService *client = OSDynamicCast(IOService, child);
        if (!client || !interface->isOpen(client))
            continue;
        const char *cls = client->getMetaClass() ? client->getMetaClass()->getClassName() : "?";
        const char *name = client->getName();
        snprintf(out, outSize, "%s (%s)", name ? name : "?", cls);
        break;
    }
    children->release();
}

IOService *IntelBTIdleBTInterface::probe(IOService *provider, SInt32 *score)
{
    // The personality matches every Bluetooth interface (class 0xE0, subclass 1, protocol 1), because IOUSBHostFamily
    // does not accept idVendor + bInterfaceClass as a matching combination. Only Intel controllers are kept here.
    if (!pluginActive)
        return nullptr;
    diagInc(diag.btIfProbes);
    IOUSBHostInterface *candidate = OSDynamicCast(IOUSBHostInterface, provider);
    IOUSBHostDevice *device = candidate ? OSDynamicCast(IOUSBHostDevice, candidate->getProvider()) : nullptr;
    const StandardUSB::DeviceDescriptor *deviceDescriptor = device ? device->getDeviceDescriptor() : nullptr;
    const StandardUSB::InterfaceDescriptor *descriptor = candidate ? candidate->getInterfaceDescriptor() : nullptr;
    unsigned ifNumber = descriptor ? descriptor->bInterfaceNumber : 0xFF;

    if (checkKernelArgument("-ibtidlenobtopen")) {
        diagSet(diag.btIfLast, "if %u: disabled by boot-arg", ifNumber);
        publishDiag();
        return nullptr;
    }
    // Without the open handover, holding the interface would lock bluetoothd out (the 1.6.x failure). The interface can
    // be matched before Lilu has patched IOUSBHostFamily; tryOpen() waits for the route then.
    if (diagGet(diag.openRouteError) > 0 || !btIfRegistryLock) {
        diagSet(diag.btIfLast, "if %u: declined, open handover not available", ifNumber);
        publishDiag();
        return nullptr;
    }
    if (!deviceDescriptor) {
        diagSet(diag.btIfLast, "if %u: declined, no device descriptor", ifNumber);
        publishDiag();
        return nullptr;
    }
    uint16_t vendor = deviceDescriptor->idVendor;
    uint16_t product = deviceDescriptor->idProduct;
    if (vendor != VENDOR_USB_INTEL) {
        diagSet(diag.btIfLast, "if %u: declined, not Intel (%04x:%04x)", ifNumber, vendor, product);
        publishDiag();
        return nullptr;
    }
    diagSet(diag.btIfLast, "if %u: probed (%04x:%04x)", ifNumber, vendor, product);
    publishDiag();
    return IOService::probe(provider, score);
}

bool IntelBTIdleBTInterface::start(IOService *provider)
{
    if (!IOService::start(provider))
        return false;
    // Released in free(), which also runs if this function fails.
    interface = OSDynamicCast(IOUSBHostInterface, provider);
    if (interface)
        interface->retain();
    workLoop = interface ? interface->getWorkLoop() : nullptr;
    if (workLoop)
        workLoop->retain();
    lock = IOLockAlloc();
    retryCall = thread_call_allocate(tryOpenThunk, this);
    const StandardUSB::InterfaceDescriptor *descriptor = interface ? interface->getInterfaceDescriptor() : nullptr;
    number = descriptor ? descriptor->bInterfaceNumber : 0xFF;
    bool ok = interface && workLoop && lock && retryCall;
    if (ok && !btIfRegister(interface, this)) {
        btIfLog(interface, "declined, holder registry full");
        ok = false;
    }
    if (!ok) {
        IOService::stop(provider);
        return false;
    }
    btIfLog(interface, "matched, waiting for firmware");
    // Never open from start(): IntelBluetoothFirmware opens interface 0 itself while it uploads the firmware.
    schedule(1);
    return true;
}

void IntelBTIdleBTInterface::schedule(uint32_t seconds)
{
    if (!lock || !retryCall)
        return;
    uint64_t deadline;
    clock_interval_to_deadline(seconds, kSecondScale, &deadline);
    // Armed under the lock, so shutDown() can't miss a check armed after it set terminating. A pending check is only
    // moved forward: the regular check a running tryOpen() asks for at its end must not put off the one a client's
    // close asked for meanwhile.
    IOLockLock(lock);
    if (!terminating && (nextCheck == 0 || deadline < nextCheck)) {
        nextCheck = deadline;
        // Every armed or running check owns a reference, so shutDown() doesn't have to wait for one.
        retain();
        if (thread_call_enter_delayed(retryCall, deadline))
            release();  // was armed already and has its reference
    }
    IOLockUnlock(lock);
}

void IntelBTIdleBTInterface::tryOpenThunk(thread_call_param_t self, thread_call_param_t)
{
    auto holder = static_cast<IntelBTIdleBTInterface *>(self);
    holder->onWorkLoop(tryOpenGated);
    // Can be the last reference; a thread call may free itself while it runs.
    holder->release();
}

IOReturn IntelBTIdleBTInterface::tryOpenGated(OSObject *target, void *, void *, void *, void *)
{
    static_cast<IntelBTIdleBTInterface *>(target)->tryOpen();
    return kIOReturnSuccess;
}

void IntelBTIdleBTInterface::publishState(const char *state)
{
    if (number > 1)
        return;
    uint32_t policy = interface->getIdlePolicy();
    // Only publish when the state actually changed, so the periodic check doesn't rebuild the dictionary.
    if (diagSet(diag.btIfState[number], "%s, policy %u ms", state, policy))
        publishDiag();
}

// IOUSBHostInterface::open and close run on the interface's work loop. Doing the checks that belong to them there as well
// makes each pair one step for every other client, without a lock of our own (see the lock's comment in the header).
IOReturn IntelBTIdleBTInterface::onWorkLoop(IOWorkLoop::Action action, void *arg)
{
    return workLoop->runAction(action, this, arg);
}

IOReturn IntelBTIdleBTInterface::openGated(OSObject *target, void *result, void *, void *, void *)
{
    auto self = static_cast<IntelBTIdleBTInterface *>(target);
    auto &out = *static_cast<OpenResult *>(result);
    if (__atomic_load_n(&self->clientOpens, __ATOMIC_SEQ_CST))
        out = Busy;
    else if (self->interface->isOpen())
        out = OtherOwner;
    else
        out = self->interface->open(self) ? Opened : Failed;
    return kIOReturnSuccess;
}

IOReturn IntelBTIdleBTInterface::closeGated(OSObject *target, void *, void *, void *, void *)
{
    auto self = static_cast<IntelBTIdleBTInterface *>(target);
    if (!self->interface->isOpen(self))
        return kIOReturnNotOpen;
    self->interface->close(self);
    return kIOReturnSuccess;
}

IntelBTIdleBTInterface::OpenResult IntelBTIdleBTInterface::openIfFree()
{
    OpenResult result = Failed;
    onWorkLoop(openGated, &result);
    return result;
}

bool IntelBTIdleBTInterface::closeIfHeld()
{
    return onWorkLoop(closeGated) == kIOReturnSuccess;
}

bool IntelBTIdleBTInterface::isTerminating()
{
    IOLockLock(lock);
    bool result = terminating;
    IOLockUnlock(lock);
    return result;
}

// Runs with the work loop's gate held. shutDown() sets terminating and then takes the gate to close, so a check either
// finishes before that close or sees terminating here and doesn't touch the interface any more.
void IntelBTIdleBTInterface::tryOpen()
{
    IOLockLock(lock);
    nextCheck = 0;
    bool skip = terminating;
    IOLockUnlock(lock);
    if (skip)
        return;

    const int openRouteError = diagGet(diag.openRouteError);
    if (openRouteError > 0) {
        // Never hold the interface without the handover, see probe().
        publishState("not held, open handover not available");
        return;
    }
    if (openRouteError < 0) {
        publishState("waiting for the open route");
        schedule(1);
        return;
    }

    IOUSBHostDevice *device = OSDynamicCast(IOUSBHostDevice, interface->getProvider());
    OSBoolean *loaded = device ? OSDynamicCast(OSBoolean, device->getProperty("FirmwareLoaded")) : nullptr;
    if (!loaded || !loaded->isTrue()) {
        // Keep waiting for the firmware for about two minutes, then slow down.
        tries++;
        schedule(tries < 120 ? 1 : 10);
        return;
    }

    const uint32_t pollSeconds = diagGet(diag.closeHookRouted) ? kSafetyPollSeconds : kFallbackPollSeconds;

    if (interface->isOpen(this)) {
        // The policy can be reset to 0 behind our back (wake, a USB reset). With Bluetooth off nobody opens a pipe,
        // so the copyPipe route never sees it: put it back here, or the device stays awake until the next handover.
        IOReturn ret = kIOReturnSuccess;
        uint32_t before = interface->getIdlePolicy();
        if (before != idleTimeoutMs) {
            ret = interface->setIdlePolicy(idleTimeoutMs);
            if (before == 0)
                diagInc(diag.interfaceFoundZero);
            btIfLog(interface, ret == kIOReturnSuccess ? "held, idle policy restored" :
                    "held, idle policy could not be restored", ret);
        }
        publishState("held by IntelBTIdle");
        schedule(ret == kIOReturnSuccess ? pollSeconds : min(pollSeconds, 10U));
        return;
    }

    if (interface->isOpen()) {
        // bluetoothd (Bluetooth on) or another client has it. Leave it alone; its close will tell us.
        __atomic_store_n(&freePolls, 0U, __ATOMIC_SEQ_CST);
        char owner[64];
        interfaceOwner(interface, owner, sizeof(owner));
        char state[96];
        snprintf(state, sizeof(state), "open by %s", owner);
        publishState(state);
        schedule(pollSeconds);
        return;
    }

    // Nobody has it. Wait for two checks in a row, so a client that is in the middle of reopening it gets there first.
    if (__atomic_add_fetch(&freePolls, 1U, __ATOMIC_SEQ_CST) < 2) {
        publishState("free");
        schedule(kConfirmSeconds);
        return;
    }

    OpenResult result = openIfFree();
    if (result != Opened) {
        // Busy or taken meanwhile: a client was faster. Start over with the two checks.
        __atomic_store_n(&freePolls, 0U, __ATOMIC_SEQ_CST);
        if (result == Failed && diagSet(diag.btIfLast, "if %u: open failed, will retry", number))
            publishDiag();
        schedule(kConfirmSeconds);
        return;
    }
    if (isTerminating()) {
        // open() may let go of the gate while it sleeps, so shutDown() can have run its close before this open finished.
        closeIfHeld();
        return;
    }
    IOReturn ret = interface->setIdlePolicy(idleTimeoutMs);
    if (ret == kIOReturnSuccess)
        interface->setProperty("IdlePolicyMs", idleTimeoutMs, 32);
    diagInc(diag.btIfOpened);
    btIfLog(interface, ret == kIOReturnSuccess ? "opened while free, idle policy set" :
            "opened while free, idle policy failed", ret);
    publishState("held by IntelBTIdle");
    schedule(ret == kIOReturnSuccess ? pollSeconds : min(pollSeconds, 10U));
}

IOReturn IntelBTIdleBTInterface::message(UInt32 type, IOService *provider, void *argument)
{
    if (type == kIOMessageServiceIsRequestingClose && provider && provider == interface) {
        // Someone asked for the interface with kIOServiceSeize: give it up straight away.
        // IOService::open delivers this message with the interface's gate and arbitration lock held; both are recursive.
        __atomic_store_n(&freePolls, 0U, __ATOMIC_SEQ_CST);
        if (closeIfHeld()) {
            diagInc(diag.btIfYielded);
            btIfLog(interface, "yielded on close request");
        }
        schedule(kConfirmSeconds);
        return kIOReturnSuccess;
    }
    return IOService::message(type, provider, argument);
}

// Stops the holder for good. Order matters: first no new checks, then close, and only then leave the registry.
// Unregistering before the close would leave a window in which the interface is still held but the open route can no
// longer find it to hand it over.
// Must never wait for a running check: IOService calls willTerminate and stop with the interface's gate held (see
// _workLoopAction in XNU's IOService.cpp), and the check needs that gate.
void IntelBTIdleBTInterface::shutDown()
{
    bool cancelled = false;
    if (lock) {
        IOLockLock(lock);
        terminating = true;
        cancelled = retryCall && thread_call_cancel(retryCall);
        IOLockUnlock(lock);
    }
    if (cancelled)
        release();  // the reference of the armed check
    if (workLoop)
        closeIfHeld();
    btIfUnregister(this);
}

bool IntelBTIdleBTInterface::willTerminate(IOService *provider, IOOptionBits options)
{
    shutDown();
    return IOService::willTerminate(provider, options);
}

void IntelBTIdleBTInterface::stop(IOService *provider)
{
    shutDown();
    IOService::stop(provider);
}

void IntelBTIdleBTInterface::free()
{
    // Only reached once nothing holds a reference any more, so no route can be using these and no check is armed. This
    // can run inside the last check itself, so don't wait for it here.
    if (retryCall) {
        thread_call_free(retryCall);
        retryCall = nullptr;
    }
    if (lock) {
        IOLockFree(lock);
        lock = nullptr;
    }
    OSSafeReleaseNULL(workLoop);
    OSSafeReleaseNULL(interface);
    IOService::free();
}
