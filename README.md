# IntelBTIdle

USB idle suspend for **Intel USB Bluetooth** on Hackintosh (macOS Monterey to Tahoe), as a [Lilu](https://github.com/acidanthera/Lilu) plugin. It can also idle-suspend USB cameras you list in its Info.plist.

Real Macs use UART/PCIe Bluetooth, so macOS never lets a USB Bluetooth controller suspend. Its USB port, and often the whole USB controller it sits on, stays awake all the time. IntelBTIdle fixes that:

- **Bluetooth off:** the controller suspends nearly 100% of the time.
- **Bluetooth on:** it suspends whenever the radio is quiet long enough, which on macOS is rare (see [Limits](#limits)).

Everything is on by default. No boot-args are needed.

## What it does

- **Sets the idle policy.** Once IntelBluetoothFirmware has loaded the firmware, IntelBTIdle sets a 2 s idle policy on the Bluetooth interfaces and on the two IN pipes that always have a read waiting (HCI events `0x81`, ACL data `0x82`). The controller then suspends when idle and wakes itself by remote wakeup when it has data. This logic comes from [IntelBTPatcher PR #3](https://github.com/lshbluesky/IntelBluetoothFirmware/pull/3) (rodgod-rr).
- **Keeps the policy counting with Bluetooth off.** When Bluetooth is turned off, `bluetoothd` closes the Bluetooth interfaces, and macOS ignores the idle policy of interfaces nobody has open. IntelBTIdle opens them while they're free and hands them back the instant anything else opens them, so `bluetoothd` always gets them first.
- **Cameras (optional, per device).** For the camera(s) set in Info.plist (default: the MateBook 16's): idle policy on all of their interfaces, plus on their status (interrupt IN) pipe. Video pipes are left alone.

It patches three functions in Apple's IOUSBHostFamily (`IOUSBHostInterface::copyPipe`, `open`, `close`) and nothing else. It doesn't touch any other kext's driver, and nothing in Bluetooth or HCI code.

## What it doesn't do

- It doesn't load firmware or make Bluetooth work. That's IntelBluetoothFirmware's job.
- It doesn't change AirDrop, Handoff, Continuity or scanning behaviour.
- It doesn't depend on USB port or controller names, the USB map or SMBIOS. It finds devices by vendor/product ID and class.
- It doesn't help non-Intel Bluetooth.

## Requirements

- Lilu
- [lshbluesky/IntelBluetoothFirmware](https://github.com/lshbluesky/IntelBluetoothFirmware) **2.5.4 or newer**
- Intel USB Bluetooth (vendor `8087`)

In OpenCore, add it under Kernel → Add **after** Lilu and IntelBluetoothFirmware.

**Compatibility:**

| Kext | |
|---|---|
| BTLEAdvFixup ([ForbiddenItlwm](https://github.com/retropineaple/ForbiddenItlwm)) | ✅ works together (this is the main reason IntelBTIdle exists) |
| BlueToolFixup | ✅ works together |
| IntelBTPatcher **with PR #3** | ❌ don't combine: both set the same policies. Use one or the other. |
| Bluesnooze (turns Bluetooth off for sleep) | ✅ works well with it |

## Limits

With Bluetooth on, macOS constantly scans for nearby devices (Continuity: AirDrop, Handoff, Find My). In a measured minute with nothing connected, the controller sent about 4.5 events a second, mostly broadcasts from ~20 nearby devices, and never stayed quiet long enough to suspend: it needs about 4 s of silence. So **with Bluetooth on, expect it to stay mostly awake.** That's macOS's behaviour; Windows suspends it because its Bluetooth stack doesn't scan constantly. Turning Bluetooth off, or letting Bluesnooze do it at sleep, gives the full saving.

## Tested hardware

| Device | ID | macOS | Result |
|---|---|---|---|
| Intel Bluetooth (AX210 family), Huawei MateBook 16 (Ryzen 7 5800H) | `8087:0032` | Tahoe 26 | Bluetooth off: ~99% suspended. Bluetooth on toggling, sleep/wake, cold boot, mouse, headset mic: all fine. |
| HD Camera, Huawei MateBook 16 | `3277:0003` | Tahoe 26 | 97–99% suspended when unused; video works. |

Tested on one machine so far. Reports for other controllers and cameras (working or not) are very welcome. Please open an issue with your IDs and the output of the checks below.

## Checking that it works

```bash
# The routes are in place and the Bluetooth interfaces are handled
ioreg -rc IOResources -w0 -d1 | grep -oE '"(Version|HookRouted|OpenHookRouted|CloseHookRouted|BTInterfacesOpened|BTInterfaceYielded)"=[^,}]+|"BTInterface(0|1)"="[^"]*"'
```
`HookRouted`, `OpenHookRouted` and `CloseHookRouted` should all be `Yes`. With Bluetooth off, `BTInterface0`/`BTInterface1` should say "held by IntelBTIdle" within ~15 s. With Bluetooth on, they should say "open by bluetoothd".

```bash
# Suspended time of each USB port and controller. Run twice, a minute apart, with Bluetooth off.
ioreg -rc AppleUSBHostPort -w0 -d1 | grep -E '^\+-o|kPowerStateSuspended'
ioreg -rc AppleUSBXHCIPCI -w0 -d1 | grep -oE '^\+-o XHC[0-9]|"kPowerStateSuspended"="[^"]*"'
```
Find the port the Bluetooth controller is on (`ioreg -rn "Bluetooth USB Host Controller" -w0 -d1` shows its location). Its `kPowerStateSuspended` time, and its USB controller's, should grow by nearly the full minute. Empty ports always count up, so they don't prove anything.

## Building with `scripts/build.sh`

Optional. Run this **on the Hackintosh itself**. It finds your USB camera(s), builds the kext and writes the camera IDs into it, so you don't edit the Info.plist by hand (see [Your camera](#your-camera) for what it replaces). It treats every USB device with a video interface as a camera, a capture card included; use `--camera VID:PID` to pick exactly which ones.

```bash
git clone https://github.com/brkbrlz16/IntelBTIdle
cd IntelBTIdle
bash scripts/build.sh
```

You need Xcode (or the command line tools) and network access on the first run: it downloads MacKernelSDK and Lilu, the same steps as the CI workflow. The result is `build/Release/IntelBTIdle.kext` and the matching `IntelBTIdle-<version>-<config>.zip` next to it (both carry your camera IDs). Copy the kext to `EFI/OC/Kexts/` as usual.

| Option | Effect |
|---|---|
| *(none)* | Detect cameras (USB devices with a Video-class interface), build Release |
| `--camera VID:PID` | Use these IDs instead of detecting, in hex, e.g. `--camera 1bcf:28c4`. Repeat for more cameras |
| `--no-detect` | Keep the camera entry from the Info.plist as shipped |
| `--debug` | Debug build instead of Release |

If no camera is found it says so and keeps the default entry. Only the built kext is changed (and re-signed ad hoc); the source Info.plist is left alone, so nothing needs redoing after you update the repo. Afterwards, check `CamDevicesMarked` as described below.

## Your camera

IntelBTIdle's Info.plist has one camera entry, `IntelBTIdleCamera-1`, set by default to the Huawei MateBook 16's HD Camera (`3277:0003`). **MateBook 16 owners don't need to change anything.** On any other machine that entry matches nothing and does nothing, until you put your own camera's IDs in:

1. **Find your camera's IDs:** `system_profiler SPUSBDataType` (or System Information → USB) shows its Vendor ID and Product ID, e.g. `0x3277` / `0x0003`.
2. **Open `IntelBTIdle.kext/Contents/Info.plist`** in ProperTree or another plist editor. Under `IOKitPersonalities` → `IntelBTIdleCamera-1`, change `idVendor` and `idProduct` to your camera's IDs **in decimal** (`0x3277` = 12919, `0x0003` = 3). Leave the other keys as they are.
3. **Reboot.** `CamDevicesMarked` in the diagnostics should be 1 or more, and the camera's port should start gaining suspended time while no app uses it.
4. **Test video** (Photo Booth, FaceTime) a few times, including after sleep. Not every camera handles suspend well; if yours misbehaves, put the old values back or use `-ibtidlenocam`.

### Optional: rename the camera

Each camera entry also has two keys for its name, **off by default**:

| Key | Default | Meaning |
|---|---|---|
| `RenameCamera` | `false` | set to `true` to rename the camera |
| `ProductName` | `FaceTime HD Camera` | the new name; change it to anything you like |

With `RenameCamera` on, IntelBTIdle sets the camera's registry name and its `USB Product Name` / `kUSBProductString` properties at boot. That's what System Information → USB and `ioreg` show. Vendor and product IDs aren't touched, so the camera's driver still recognises it. Apps that ask the camera itself for its name (the camera list in FaceTime, Photo Booth or System Information → Camera) may still show the original name; that comes from the camera's firmware and can't be changed from the Mac. The rename works even with `-ibtidlenocam`; `CamRenamed` in the diagnostics shows whether it happened. Set it back to `false` to undo it on the next boot.

More than one camera? Duplicate the entry (`IntelBTIdleCamera-2`, …) with the other IDs. Remember to redo your edit after updating the kext.

## Tests

`Tests/holder_test.cpp` runs the real driver code against a small mock of IOKit and Lilu (`Tests/mock`), without macOS or a controller. The build commands are at the top of the file; CI runs it on every push.

## Boot-args

None are needed. These only turn things off:

| Boot-arg | Effect |
|---|---|
| `-ibtidlenobtopen` | Doesn't hold the Bluetooth interfaces while Bluetooth is off |
| `-ibtidlenocam` | No camera handling |
| `ibtidle=<ms>` | Idle timeout in milliseconds (default `2000`; `0` disables everything). Don't go much lower: PR #3 saw controllers stop requesting remote wakeup after many very short cycles. |
| `-ibtidleoff` | Disables the plugin (Lilu standard) |
| `-ibtidledbg` / `-ibtidlebeta` | Debug logging (DEBUG build) / allow macOS newer than Tahoe |

## Diagnostics

The plugin publishes its state as the `IntelBTIdle` dictionary on IOResources:

```bash
ioreg -rc IOResources -w0 -d1 | grep '"IntelBTIdle"'
```

| Key | Meaning |
|---|---|
| `Version`, `IdleTimeoutMs` | version and timeout in use |
| `HookRouted`, `OpenHookRouted`, `CloseHookRouted` (+ `…RouteError`) | whether each of the three routes is in place (`RouteError` 0 = in place, 1 = failed, 4294967295 = not tried yet). Without `open`, the interface holder doesn't run. Without `close`, it checks every 5 s instead. |
| `PolicyApplied`, `LastResult` | Bluetooth idle policies set, and the last change |
| `InterfaceFoundZero`, `PipeFoundZero` | policies found reset to 0 (a few after each Bluetooth start or wake are normal). With Bluetooth off, the holder puts a reset interface policy back at its next check. |
| `BTInterface0`, `BTInterface1` | who has each Bluetooth interface open, and its current idle policy |
| `BTInterfacesOpened`, `BTInterfaceYielded`, `BTInterfaceLast` | interfaces the holder opened, handed back, and its last event |
| `BTInterfaceProbes` | Bluetooth interfaces offered to the holder; 0 means it never matched |
| `BTInterfaceOtherOpens`, `BTInterfaceOtherCloses` | opens/closes of Bluetooth interfaces by other clients |
| `CamDevicesMarked`, `CamInterfacePolicySet`, `CamPipePolicySet`, `CamRenamed`, `CamLastResult` | cameras recognised from Info.plist, policies set, cameras renamed, last change |

## Background

Started as a standalone copy of IntelBTPatcher PR #3's idle policy, for setups that can't use IntelBTPatcher because they need BTLEAdvFixup. Measurements then showed that macOS also ignores the policy whenever `bluetoothd` closes the interfaces (Bluetooth off), hence the interface holder (1.7.0) and the open/close routes (1.7.0/1.8.0). Earlier versions also took IntelBluetoothFirmware out of the power tree and filtered `bluetoothd`'s idle assertions. Testing showed neither was needed, so both are gone. Since 1.9.0, camera support is driven by Info.plist instead of a hard-coded ID. 1.9.1 fixes a possible deadlock when another client seizes a held interface, makes the diagnostics thread-safe, restores the holder's idle policy after it is reset (for example on wake), and gives the holder its own match category so it never competes with other interface drivers (contributed by amane1234). 1.9.2 adds the optional camera rename.

1.9.3 (also contributed by amane1234) fixes failed routes being reported as working (the holder could then lock `bluetoothd` out), a deadlock when a client opens an interface with the USB work loop held, a check that could still be running after the holder had shut down (controller unplugged or reset), and an interface staying free for up to a minute after a client closed it during a check or failed to open it. It also takes interfaces that were matched before Lilu had patched IOUSBHostFamily.

1.9.4 fixes a rare deadlock when the controller disappears (wake, USB reset) exactly while a check runs: macOS shuts the holder down with the USB work loop held, and the holder waited for a check that needed the same work loop.

## Credits and license

- Idle-policy logic: rodgod-rr, [lshbluesky/IntelBluetoothFirmware PR #3](https://github.com/lshbluesky/IntelBluetoothFirmware/pull/3)
- IntelBTPatcher / IntelBluetoothFirmware: zxystd, OpenIntelWireless, lshbluesky
- **[amane1234](https://github.com/amane1234/IntelBTIdle)**: the 1.9.1 and 1.9.3 driver fixes (deadlocks, route checks, thread safety, shutdown), `scripts/build.sh` and the automated tests
- Project and CI template: acidanthera (Lilu, MacKernelSDK)
- Written with Claude (Anthropic)

GPL-3.0-only, because it contains code adapted from IntelBTPatcher. See [LICENSE](LICENSE).
