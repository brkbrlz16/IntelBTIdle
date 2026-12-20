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

static void publishDiag()
{
    IOService *resources = IOService::getResourceService();
    OSDictionary *dict = OSDictionary::withCapacity(32);
    if (!resources || !dict) {
        OSSafeReleaseNULL(dict);
        return;
    }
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

    diag.kextSeen = true;

    // Each route is requested separately, so a symbol missing on some macOS version only disables its own feature.
    auto route = [&](const char *symbol, void *replacement, mach_vm_address_t &original, bool &routed, int &error) {
        KernelPatcher::RouteRequest request {symbol, replacement, original};
        patcher.routeMultiple(index, &request, 1, address, size);
        error = static_cast<int>(patcher.getError());
        if (patcher.getError() == KernelPatcher::Error::NoError) {
            routed = true;
            SYSLOG(DRV_NAME, "routed %s", symbol);
        } else {
            SYSLOG(DRV_NAME, "failed to resolve %s, error = %d", symbol, static_cast<int>(patcher.getError()));
            patcher.clearError();
        }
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
        if (setInterface)
            interface->setProperty("IdlePolicyMs", idleTimeoutMs, 32);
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

bool IntelBTIdlePlugin::newInterfaceOpen(void *that, IOService *forClient, IOOptionBits options, void *arg)
{
    IntelBTIdleBTInterface::handOver(static_cast<IOUSBHostInterface *>(that), forClient);
    return FunctionCast(newInterfaceOpen, callbackIBTIdle->orgInterfaceOpen)(that, forClient, options, arg);
}

void IntelBTIdlePlugin::newInterfaceClose(void *that, IOService *forClient, IOOptionBits options)
{
    FunctionCast(newInterfaceClose, callbackIBTIdle->orgInterfaceClose)(that, forClient, options);
    IntelBTIdleBTInterface::otherClosed(static_cast<IOUSBHostInterface *>(that), forClient);
}

void IntelBTIdleBTInterface::handOver(IOUSBHostInterface *iface, IOService *client)
{
    IntelBTIdleBTInterface *drv = btIfLookup(iface, client);
    if (drv) {
        drv->yieldTo(client);
        drv->release();
    }
}

void IntelBTIdleBTInterface::otherClosed(IOUSBHostInterface *iface, IOService *client)
{
    IntelBTIdleBTInterface *drv = btIfLookup(iface, client);
    if (drv) {
        // Only schedules a check: never opens or takes opLock here, since this runs inside someone else's close.
        diagInc(diag.btIfOtherCloses);
        drv->schedule(kConfirmSeconds);
        drv->release();
    }
}

OSDefineMetaClassAndStructors(IntelBTIdleBTInterface, IOService)

static void btIfLog(IOUSBHostInterface *interface, const char *what, IOReturn ret = kIOReturnSuccess)
{
    const StandardUSB::InterfaceDescriptor *descriptor = interface ? interface->getInterfaceDescriptor() : nullptr;
    diagSet(diag.btIfLast, "if %u: %s (0x%x)", descriptor ? descriptor->bInterfaceNumber : 0xFF, what, ret);
    publishDiag();
}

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
    // Without the open handover, holding the interface would lock bluetoothd out (the 1.6.x failure).
    if (!diag.openHookRouted || !btIfRegistryLock) {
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
    interface = OSDynamicCast(IOUSBHostInterface, provider);
    lock = IOLockAlloc();
    opLock = IOLockAlloc();
    retryCall = thread_call_allocate(tryOpenThunk, this);
    bool ok = interface && lock && opLock && retryCall;
    if (ok && !btIfRegister(interface, this)) {
        btIfLog(interface, "declined, holder registry full");
        ok = false;
    }
    if (!ok) {
        // free() releases the locks and the thread call.
        interface = nullptr;
        IOService::stop(provider);
        return false;
    }
    const StandardUSB::InterfaceDescriptor *descriptor = interface->getInterfaceDescriptor();
    number = descriptor ? descriptor->bInterfaceNumber : 0xFF;
    btIfLog(interface, "matched, waiting for firmware");
    // Never open from start(): IntelBluetoothFirmware opens interface 0 itself while it uploads the firmware.
    schedule(1);
    return true;
}

void IntelBTIdleBTInterface::schedule(uint32_t seconds)
{
    if (!lock || !retryCall)
        return;
    IOLockLock(lock);
    bool skip = terminating;
    IOLockUnlock(lock);
    if (skip)
        return;
    // A pending check is moved to the new deadline.
    uint64_t deadline;
    clock_interval_to_deadline(seconds, kSecondScale, &deadline);
    thread_call_enter_delayed(retryCall, deadline);
}

void IntelBTIdleBTInterface::tryOpenThunk(thread_call_param_t self, thread_call_param_t)
{
    static_cast<IntelBTIdleBTInterface *>(self)->tryOpen();
}

void IntelBTIdleBTInterface::publishState(const char *state)
{
    if (number > 1 || !opLock)
        return;
    IOLockLock(opLock);
    uint32_t policy = interface ? interface->getIdlePolicy() : 0;
    IOLockUnlock(opLock);
    char text[sizeof(diag.btIfState[0])];
    snprintf(text, sizeof(text), "%s, policy %u ms", state, policy);
    // Only publish when the state actually changed, so the periodic check doesn't rebuild the dictionary.
    if (diagSet(diag.btIfState[number], "%s", text))
        publishDiag();
}

void IntelBTIdleBTInterface::tryOpen()
{
    if (!lock || !opLock)
        return;
    IOLockLock(lock);
    bool skip = terminating;
    IOLockUnlock(lock);
    if (skip)
        return;

    const uint32_t pollSeconds = diag.closeHookRouted ? kSafetyPollSeconds : kFallbackPollSeconds;

    IOLockLock(opLock);
    if (!interface) {
        IOLockUnlock(opLock);
        return;
    }

    IOUSBHostDevice *device = OSDynamicCast(IOUSBHostDevice, interface->getProvider());
    OSBoolean *loaded = device ? OSDynamicCast(OSBoolean, device->getProperty("FirmwareLoaded")) : nullptr;
    if (!loaded || !loaded->isTrue()) {
        IOLockUnlock(opLock);
        // Keep waiting for the firmware for about two minutes, then slow down.
        tries++;
        schedule(tries < 120 ? 1 : 10);
        return;
    }

    if (interface->isOpen(this)) {
        // The policy can be reset to 0 behind our back (wake, a USB reset). With Bluetooth off nobody opens a pipe,
        // so the copyPipe route never sees it: put it back here, or the device stays awake until the next handover.
        IOReturn ret = kIOReturnSuccess;
        uint32_t before = interface->getIdlePolicy();
        bool reapplied = before != idleTimeoutMs;
        if (reapplied)
            ret = interface->setIdlePolicy(idleTimeoutMs);
        IOLockUnlock(opLock);
        if (reapplied) {
            if (before == 0)
                diagInc(diag.interfaceFoundZero);
            btIfLog(interface, "held, idle policy restored", ret);
        }
        publishState("held by IntelBTIdle");
        schedule(pollSeconds);
        return;
    }

    if (interface->isOpen()) {
        // bluetoothd (Bluetooth on) or another client has it. Leave it alone; its close will tell us.
        freePolls = 0;
        char owner[64];
        interfaceOwner(interface, owner, sizeof(owner));
        IOLockUnlock(opLock);
        char state[96];
        snprintf(state, sizeof(state), "open by %s", owner);
        publishState(state);
        schedule(pollSeconds);
        return;
    }

    // Nobody has it. Wait for two checks in a row, so a client that is in the middle of reopening it gets there first.
    if (++freePolls < 2) {
        IOLockUnlock(opLock);
        publishState("free");
        schedule(kConfirmSeconds);
        return;
    }

    if (!interface->open(this)) {
        IOLockUnlock(opLock);
        btIfLog(interface, "open failed, will retry");
        schedule(kConfirmSeconds);
        return;
    }
    IOReturn ret = interface->setIdlePolicy(idleTimeoutMs);
    if (ret == kIOReturnSuccess)
        interface->setProperty("IdlePolicyMs", idleTimeoutMs, 32);
    diagInc(diag.btIfOpened);
    IOLockUnlock(opLock);
    btIfLog(interface, "opened while free, idle policy set", ret);
    publishState("held by IntelBTIdle");
    schedule(pollSeconds);
}

void IntelBTIdleBTInterface::yieldTo(IOService *client)
{
    diagInc(diag.btIfOtherOpens);
    if (!opLock)
        return;
    IOLockLock(opLock);
    bool held = interface && interface->isOpen(this);
    if (held)
        interface->close(this);
    freePolls = 0;
    IOLockUnlock(opLock);
    if (held) {
        diagInc(diag.btIfYielded);
        char what[96];
        const char *cls = client && client->getMetaClass() ? client->getMetaClass()->getClassName() : "?";
        snprintf(what, sizeof(what), "handed over to %s", cls);
        btIfLog(interface, what);
        publishState("handed over");
    } else {
        publishDiag();
    }
}

void IntelBTIdleBTInterface::closeInterface()
{
    if (!opLock)
        return;
    IOLockLock(opLock);
    if (interface && interface->isOpen(this))
        interface->close(this);
    IOLockUnlock(opLock);
}

IOReturn IntelBTIdleBTInterface::message(UInt32 type, IOService *provider, void *argument)
{
    if (type == kIOMessageServiceIsRequestingClose && provider && provider == interface) {
        // Someone asked for the interface with kIOServiceSeize: give it up straight away.
        // IOService::open delivers this message with the interface's arbitration lock held, while tryOpen() holds
        // opLock and then needs that same lock (isOpen/open). Taking opLock here would deadlock, so close directly:
        // the arbitration lock (recursive on this thread) already serialises this close against our own open.
        if (provider->isOpen(this))
            provider->close(this);
        freePolls = 0;  // a plain store; tryOpen() only uses it as a hint
        diagInc(diag.btIfYielded);
        btIfLog(interface, "yielded on close request");
        return kIOReturnSuccess;
    }
    return IOService::message(type, provider, argument);
}

// Stops the holder for good. Order matters: first no new checks, then no running check, then close, and only then
// leave the registry. Unregistering before the close would leave a window in which the interface is still held but
// the open route can no longer find it to hand it over.
void IntelBTIdleBTInterface::shutDown()
{
    if (lock) {
        IOLockLock(lock);
        terminating = true;
        IOLockUnlock(lock);
    }
    if (retryCall)
        thread_call_cancel_wait(retryCall);
    closeInterface();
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
    if (opLock) {
        IOLockLock(opLock);
        interface = nullptr;
        IOLockUnlock(opLock);
    } else {
        interface = nullptr;
    }
    IOService::stop(provider);
}

void IntelBTIdleBTInterface::free()
{
    // Only reached once nothing holds a reference any more, so no route can be using these.
    if (retryCall) {
        thread_call_cancel_wait(retryCall);
        thread_call_free(retryCall);
        retryCall = nullptr;
    }
    if (lock) {
        IOLockFree(lock);
        lock = nullptr;
    }
    if (opLock) {
        IOLockFree(opLock);
        opLock = nullptr;
    }
    IOService::free();
}
