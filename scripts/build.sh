#!/bin/bash
# Builds IntelBTIdle for THIS Mac: finds the USB camera(s) and writes their IDs into the built kext's Info.plist.
# Usage: scripts/build.sh [--camera VID:PID]... [--no-detect] [--debug]
#   --camera 1bcf:28c4   add a camera by hand (hex IDs, repeatable); skips auto-detection
#   --no-detect          keep the Info.plist camera entry as shipped
#   --debug              Debug build instead of Release
# Needs Xcode (command line tools) and network access on first run (MacKernelSDK + Lilu, same steps as CI).
set -eo pipefail # no -u: the Lilu bootstrap script reads unset variables
usage=$(sed -n 2,7p "$0") # before the cd: $0 can be a relative path
cd "$(dirname "$0")/.."

cfg=Release; detect=1; cams=()
while [ $# -gt 0 ]; do
  case $1 in
    --camera) [[ ${2:-} =~ ^[0-9a-fA-F]{1,4}:[0-9a-fA-F]{1,4}$ ]] || { echo "--camera needs VID:PID in hex"; exit 1; }
              cams+=("$2"); shift ;;
    --no-detect) detect=0 ;;
    --debug) cfg=Debug ;;
    *) echo "$usage"; exit 1 ;;
  esac
  shift
done

# Prints "vendor product name" (decimal IDs) for each camera: a USB device with a Video-class (14) interface.
# A function, because bash 3.2 (macOS) parses quotes inside $(...) unreliably.
detect_cameras() {
  /usr/bin/python3 -I -c '
import plistlib, subprocess
def ioreg(cls):
    out = subprocess.run(["ioreg", "-a", "-r", "-c", cls], capture_output=True).stdout
    return plistlib.loads(out) if out.strip() else []
# ioreg -a drops properties of child nodes, so list the Video-class (14) interfaces first, then find their devices.
video = {i["IORegistryEntryID"] for i in ioreg("IOUSBHostInterface") if i.get("bInterfaceClass") == 14}
seen = set()
for d in ioreg("IOUSBHostDevice"):
    k = (d.get("idVendor"), d.get("idProduct"))
    if None not in k and k not in seen and any(c.get("IORegistryEntryID") in video for c in d.get("IORegistryEntryChildren", [])):
        seen.add(k); print(k[0], k[1], d.get("USB Product Name", "camera").replace(" ", "_"))
'
}

if [ ${#cams[@]} -eq 0 ] && [ $detect = 1 ]; then
  found=$(detect_cameras) || { echo "camera detection failed: use --camera VID:PID or --no-detect"; exit 1; }
  while read -r vid pid name; do
    [ -n "$vid" ] || continue
    id=$(printf '%04x:%04x' "$vid" "$pid"); cams+=("$id"); echo "camera found: $id $name"
  done <<< "$found"
  [ ${#cams[@]} -gt 0 ] || echo "no camera found: keeping the Info.plist default"
fi

[ -d MacKernelSDK ] || git clone --depth 1 https://github.com/acidanthera/MacKernelSDK
if [ ! -d Lilu.kext ]; then
  src=$(/usr/bin/curl -Lfs https://raw.githubusercontent.com/acidanthera/Lilu/master/Lilu/Scripts/bootstrap.sh) && eval "$src" ||
    { echo "Lilu SDK bootstrap failed"; exit 1; }
fi

kext=build/$cfg/IntelBTIdle.kext
rm -rf "$kext" # an earlier run changed its Info.plist: camera entries of that run must not survive
xcodebuild -jobs 1 -configuration "$cfg" | tail -n 3

plist=$kext/Contents/Info.plist
if [ ${#cams[@]} -gt 0 ]; then
  pb=/usr/libexec/PlistBuddy; p=:IOKitPersonalities
  $pb -c "Copy $p:IntelBTIdleCamera-1 $p:tmpcam" -c "Delete $p:IntelBTIdleCamera-1" "$plist"
  n=0
  for c in "${cams[@]}"; do
    n=$((n + 1))
    $pb -c "Copy $p:tmpcam $p:IntelBTIdleCamera-$n" \
        -c "Set $p:IntelBTIdleCamera-$n:idVendor $((16#${c%%:*}))" \
        -c "Set $p:IntelBTIdleCamera-$n:idProduct $((16#${c##*:}))" "$plist"
  done
  $pb -c "Delete $p:tmpcam" "$plist"
  codesign --force --sign - "$kext" # Info.plist changed after the build
  for z in build/$cfg/IntelBTIdle-*.zip; do [ -e "$z" ] || continue; ditto -c -k --keepParent "$kext" "$z"; done # one zip only: the original, now with the camera IDs
fi
echo "Done: $kext (cameras: ${cams[*]:-default})"
