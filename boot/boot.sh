#!/bin/sh
set -eu

base=/data/local/hud
package=$base/lyric-autostart
runtime=/run/id4-hud-lyric
units=/run/systemd/system
dropin=$units/arcreator.service.d/90-id4-hud-lyric.conf
welcome=/lge/app_ro/ar_creator/data/static_welcome/static_welcome_vw.png
ar=$base/AR_Creator_realcar_keep_welcome_brightness

check_assets() {
    sha256sum -c "$package/assets.sha256"
    test -x "$base/lyric/lyric_hud" && test -x "$ar"
}

restore_stock() {
    if [ ! -f "$dropin" ] && [ ! -f "$runtime/welcome-mounted" ]; then
        return 0
    fi
    touch "$runtime/attempted"
    systemctl stop id4-hud-lyric.service || true
    rm -f "$dropin" "$units/id4-hud-lyric.service"
    if [ -f "$runtime/welcome-mounted" ]; then
        if mountpoint -q "$welcome"; then umount "$welcome"; fi
        rm -f "$runtime/welcome-mounted"
    fi
    systemctl daemon-reload
    systemctl reset-failed arcreator.service || true
    systemctl restart arcreator.service
    echo "Restored stock AR Creator"
}

case "${1:-start}" in
    --check) check_assets; exit ;;
    start|--restore) ;;
    *) exit 2 ;;
esac

mkdir -p "$runtime"
exec 9>"$runtime/lock"
flock 9

if [ "${1:-start}" = "--restore" ]; then
    restore_stock
    exit
fi

# A restart of the HMI within the same ignition cycle must not restart AR.
[ ! -e "$runtime/attempted" ] || exit 0
[ ! -e /data/local/hud_disable ] || exit 0
[ ! -e "$units/arcreator.service.d/override.conf" ] || exit 0
check_assets
touch "$runtime/attempted"

# Wait for the factory service and compositor before applying the overlay.
tries=0
while ! systemctl is-active --quiet arcreator.service ||
      ! systemctl is-active --quiet weston.service; do
    tries=$((tries + 1))
    if [ "$tries" -ge 35 ]; then
        echo "Factory HUD or compositor did not become ready" >&2
        exit 1
    fi
    sleep 1
done

# Any existing welcome bind belongs to a separate experiment.
if mountpoint -q "$welcome"; then exit 0; fi

committed=no
cleanup() {
    if [ "$committed" != yes ]; then
        restore_stock
    fi
}
trap cleanup EXIT
trap 'exit 1' HUP INT TERM

mount --bind "$base/blank_welcome_1225x490.png" "$welcome"
touch "$runtime/welcome-mounted"
mount -o remount,bind,ro "$welcome"

mkdir -p "$units/arcreator.service.d"
install -m 0644 "$package/90-id4-hud-lyric.conf" "$dropin"
install -m 0644 "$package/id4-hud-lyric.service" "$units/id4-hud-lyric.service"
install -m 0644 "$package/id4-hud-lyric-restore.service" "$units/id4-hud-lyric-restore.service"
systemctl daemon-reload
systemctl restart arcreator.service

tries=0
while :; do
    pid=$(systemctl show -p MainPID --value arcreator.service)
    if [ "$(readlink "/proc/$pid/exe" 2>/dev/null || true)" = "$ar" ] &&
       grep -Fq "$base/hud_inject.so" "/proc/$pid/maps" 2>/dev/null; then
        break
    fi
    tries=$((tries + 1))
    if [ "$tries" -ge 20 ]; then
        echo "AR Creator did not load the HUD overlay" >&2
        exit 1
    fi
    sleep 1
done

systemctl start id4-hud-lyric.service
sleep 1
systemctl is-active --quiet id4-hud-lyric.service
committed=yes
echo "Local HUD lyric service started"
