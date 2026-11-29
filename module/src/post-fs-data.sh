#!/system/bin/sh

set -e

MODDIR=${0%/*}
if [ "$ZYGISK_ENABLED" ] && [ "$(which magisk)" ]; then
  exit 0
fi

cd "$MODDIR"

if [ "$(which magisk)" ]; then
  for file in ../*; do
    if [ -d "$file" ] && [ -d "$file/zygisk" ] && ! [ -f "$file/disable" ]; then
      if [ -f "$file/post-fs-data.sh" ]; then
        cd "$file"
        log -p i -t "zygisk-sh" "Manually trigger post-fs-data.sh for $file"

        # INFO: Don't propagate errexit
        set +e

        sh "$(realpath ./post-fs-data.sh)"

        # INFO: Re-enable errexit
        set -e

        cd "$MODDIR"
      fi
    fi
  done
fi

create_sys_perm() {
  mkdir -p $1
  chmod 555 $1
  chcon u:object_r:system_file:s0 $1
}

# INFO: On a userspace soft reboot, the existing monitor is still alive and
#         watching Zygote via pidfd_open. Do NOT wipe $TMP_PATH (which would
#         delete its active .sid socket and state.json) or spawn a duplicate.
if pidof zygisk-ptrace64 >/dev/null 2>&1 || pidof zygisk-ptrace32 >/dev/null 2>&1; then
  exit 0
fi

export TMP_PATH=/data/adb/rezygisk
rm -rf "$TMP_PATH"

mkdir -p "$TMP_PATH"

# INFO: Generate a per-boot random socket prefix so /proc/net/unix does not expose
#         static socket names (init_monitor / cp64.sock).
SID=$(od -An -tx1 -N6 /dev/urandom 2>/dev/null | tr -dc '0-9a-f')
if [ -n "$SID" ]; then
  printf '%s' "$SID" > "$TMP_PATH/.sid"
  chmod 444 "$TMP_PATH/.sid"
  chcon u:object_r:system_file:s0 "$TMP_PATH/.sid"
fi

create_sys_perm "$TMP_PATH"

# INFO: We need to cleanup the module.prop to its default state before ReZygisk writes to it
#         so that it never duplicates the module status in there.
cp "$MODDIR/module.prop.bak" "$MODDIR/module.prop"

# INFO: Utilize the one with the biggest output, as some devices with Tango have the full list
#         in ro.product.cpu.abilist but others only have a subset there, and the full list in
#         ro.system.product.cpu.abilist
CPU_ABIS_PROP1=$(getprop ro.system.product.cpu.abilist)
CPU_ABIS_PROP2=$(getprop ro.product.cpu.abilist)

if [ "${#CPU_ABIS_PROP2}" -gt "${#CPU_ABIS_PROP1}" ]; then
  CPU_ABIS=$CPU_ABIS_PROP2
else
  CPU_ABIS=$CPU_ABIS_PROP1
fi

if [[ "$CPU_ABIS" == *"arm64-v8a"* || "$CPU_ABIS" == *"x86_64"* ]]; then
  ./bin/zygisk-ptrace64 monitor &
else
  # INFO: Device is 32-bit only

  ./bin/zygisk-ptrace32 monitor &
fi

exit 0
