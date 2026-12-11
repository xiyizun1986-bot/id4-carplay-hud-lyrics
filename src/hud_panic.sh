#!/bin/sh
# hud_panic.sh — 一键停注入并恢复原厂 HUD
# 1) 立刻停画  2) 标记下次不再注入  3) 重启 AR 拿到干净缓冲
set -u

touch /dev/shm/hud_off 2>/dev/null || true
touch /data/local/hud_disable 2>/dev/null || true
sync 2>/dev/null || true

if command -v systemctl >/dev/null 2>&1; then
    systemctl restart arcreator 2>/dev/null && {
        echo "hud_panic: arcreator restarted via systemd"
        exit 0
    }
fi

pkill -f AR_Creator 2>/dev/null || killall AR_Creator 2>/dev/null || true
echo "hud_panic: AR_Creator killed; guard/service should restart it plain"
