#!/system/bin/sh

set -e

DEBUG=@DEBUG@

case "$0" in
  */*) MODDIR=$(cd "${0%/*}" && pwd) ;;
  *)   MODDIR=$(pwd) ;;
esac

if [ "$ZYGISK_ENABLED" ]; then
  if [ -f "$MODDIR/module.prop.bak" ]; then
    cp "$MODDIR/module.prop.bak" "$MODDIR/module.prop"
  fi
  sed -i "s|^description=|description=[❌ Disable Magisk's built-in Zygisk] |" "$MODDIR/module.prop"

  exit 0
fi

cd "$MODDIR"

if command -v magisk >/dev/null 2>&1; then
  for file in ../*; do
    if [ -d "$file" ] && [ -d "$file/zygisk" ] && ! [ -f "$file/disable" ]; then
      if [ -f "$file/service.sh" ]; then
        cd "$file"
        log -p i -t "zygisk-sh" "Manually trigger service.sh for $file"

        # INFO: Don't propagate errexit
        set +e

        sh "$(realpath ./service.sh)" </dev/null >/dev/null 2>&1 &

        # INFO: Re-enable errexit
        set -e

        cd "$MODDIR"
      fi
    fi
  done
fi

exit 0
