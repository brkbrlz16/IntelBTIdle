//
//  IntelBTIdle.hpp
//  IntelBTIdle
//
//  USB idle suspend for Intel USB Bluetooth controllers (and USB cameras listed in Info.plist), as a standalone
//  Lilu plugin. The idle-policy logic is taken from IntelBTPatcher (lshbluesky/IntelBluetoothFirmware PR #3 by
//  rodgod-rr), so it can be used next to kexts that replace IntelBTPatcher's other hooks (e.g. BTLEAdvFixup).
//
//  SPDX-License-Identifier: GPL-3.0-only
//

#ifndef IntelBTIdle_hpp
#define IntelBTIdle_hpp

#include <Headers/kern_patcher.hpp>
#include <kern/thread_call.h>

#include <IOKit/IOWorkLoop.h>
#include <IOKit/usb/IOUSBHostDevice.h>
#include <IOKit/usb/IOUSBHostInterface.h>
#include <IOKit/usb/IOUSBHostPipe.h>

#define DRV_NAME "ibtidle"

class IntelBTIdlePlugin {
public:
    void init();

private:
    void processKext(KernelPatcher &patcher, size_t index, mach_vm_address_t address, size_t size);
    static void *newCopyPipe(void *that, uint8_t address);
    static void enableIdlePolicy(IOService *service, void *pipe, uint8_t address);
    static bool newInterfaceOpen(void *that, IOService *forClient, IOOptionBits options, void *arg);
    static void newInterfaceClose(void *that, IOService *forClient, IOOptionBits options);

    mach_vm_address_t orgCopyPipe {};
    mach_vm_address_t orgInterfaceOpen {};
    mach_vm_address_t orgInterfaceClose {};
};

// Camera marker: matched by the IntelBTIdleCamera personalities in Info.plist (one per camera, idVendor + idProduct).
// probe() marks the device for the copyPipe hook and returns nullptr, so it never attaches.
class IntelBTIdleCamera : public IOService {
    OSDeclareDefaultStructors(IntelBTIdleCamera)

public:
    IOService *probe(IOService *provider, SInt32 *score) override;
};

// Bluetooth interface holder: bluetoothd opens both Bluetooth interfaces while Bluetooth is on and closes them when it
// is off. IOUSBHostFamily ignores the idle policy of interfaces nobody has open, so with Bluetooth off the device would
// never idle. This driver opens each Intel Bluetooth interface only while nobody else has it, sets the idle policy,
// and hands it over (closes it) the moment any other client calls IOUSBHostInterface::open on it. When another client
// closes the interface (IOUSBHostInterface::close), it checks again a few seconds later and takes it if it is still
// free. On by default; -ibtidlenobtopen turns it off.
class IntelBTIdleBTInterface : public IOService {
    OSDeclareDefaultStructors(IntelBTIdleBTInterface)

public:
    IOService *probe(IOService *provider, SInt32 *score) override;
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    void free() override;
    bool willTerminate(IOService *provider, IOOptionBits options) override;
    IOReturn message(UInt32 type, IOService *provider, void *argument) override;

    // Called from the IOUSBHostInterface::open route: gives iface up if this driver holds it, calls the original open
    // and keeps this driver from taking iface meanwhile.
    using OpenFunction = bool (*)(void *, IOService *, IOOptionBits, void *);
    static bool openForClient(OpenFunction original, IOUSBHostInterface *iface, IOService *client, IOOptionBits options,
                              void *arg);
    // Called from the IOUSBHostInterface::close route after a close by another client: checks again soon.
    static void otherClosed(IOUSBHostInterface *iface, IOService *client);

private:
    static constexpr uint32_t kConfirmSeconds = 5;       // a free interface is taken after two checks this far apart
    static constexpr uint32_t kSafetyPollSeconds = 60;   // with the close route in place
    static constexpr uint32_t kFallbackPollSeconds = 5;  // without it (1.7.0 behaviour)
    static void tryOpenThunk(thread_call_param_t self, thread_call_param_t);
    static IOReturn tryOpenGated(OSObject *target, void *, void *, void *, void *);
    static IOReturn openGated(OSObject *target, void *result, void *, void *, void *);
    static IOReturn closeGated(OSObject *target, void *, void *, void *, void *);
    enum OpenResult { Opened, Busy, OtherOwner, Failed };
    void tryOpen();
    bool isTerminating();
    OpenResult openIfFree();
    bool closeIfHeld();
    IOReturn onWorkLoop(IOWorkLoop::Action action, void *arg = nullptr);
    void schedule(uint32_t seconds);
    void shutDown();
    void publishState(const char *state);

    // Retained from start() to free(): the open/close routes can still hold a reference to this driver while it stops.
    // The lock and the thread call are freed in free() for the same reason.
    IOUSBHostInterface *interface {nullptr};
    IOWorkLoop *workLoop {nullptr};  // the interface's; its gate also serialises the checks
    thread_call_t retryCall {nullptr};
    // Protects terminating and nextCheck. Nothing else is taken while it is held. There is deliberately no lock around
    // open and close: IOUSBHostInterface takes its work loop's gate for them and clients may call open with that gate
    // already held, so a lock of our own would be taken in both orders.
    IOLock *lock {nullptr};
    bool terminating {false};
    uint64_t nextCheck {0};      // deadline of the pending check, 0 if none
    // Accessed atomically
    uint32_t clientOpens {0};    // calls of IOUSBHostInterface::open by other clients in progress
    uint32_t freePolls {0};
    uint32_t tries {0};          // only used by tryOpen()
    unsigned number {0xFF};
};

#endif /* IntelBTIdle_hpp */
