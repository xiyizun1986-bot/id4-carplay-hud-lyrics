#!/bin/sh
cd /lge/app_ro/ar_creator || exit 1
export ARC_ICAS3_VARIANT_ID="$(cat /sys/devices/platform/common_gpio_default/variant_id)"
. ./config.env
export LD_PRELOAD=/data/local/hud/hud_inject.so
export HUD_SLEEP_PUMP=1
export HUD_MODE=overlay
exec /data/local/hud/AR_Creator_realcar_keep_welcome_brightness "$SET_MODE"
