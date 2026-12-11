#!/usr/bin/env python3
"""Bridge the car's current lyric title to the existing HUDR rectangle channel."""
from pathlib import Path
import json
import signal
import subprocess
import sys
import time

ROOT = Path(__file__).resolve().parent
RENDERER = ROOT / "lyric_renderer"
FRAME = ROOT / "lyric_current.bin"
POLL_URL = "http://[::1]:49533/smartphoneintegration/playbackItems/"
POLL_INTERVAL = 0.8
STALE_AFTER = 2.0
PAUSE_AFTER = 2.0

sequence = 7000
last_sent = None
last_success = time.monotonic()
last_position = None
last_item = None
position_still_since = None
paused = False
running = True


def log(message):
    print(f"{time.strftime('%H:%M:%S')} {message}", flush=True)


def fetch():
    command = ("curl -g --noproxy '*' --connect-timeout 1 --max-time 2 -fsS "
               f"'{POLL_URL}'")
    started = time.monotonic()
    result = subprocess.run(["ssh", "id4", command], capture_output=True, timeout=5)
    elapsed_ms = (time.monotonic() - started) * 1000
    if result.returncode:
        raise RuntimeError(result.stderr.decode("utf-8", "replace").strip())
    payload = json.loads(result.stdout)
    items = payload.get("data") if isinstance(payload, dict) else None
    if not isinstance(items, list) or len(items) != 1:
        return None, elapsed_ms
    return items[0], elapsed_ms


def send(text):
    global sequence, last_sent
    sequence += 1
    rendered = subprocess.run(
        [str(RENDERER), text, str(FRAME), str(sequence)],
        capture_output=True, text=True, timeout=10)
    if rendered.returncode:
        raise RuntimeError(rendered.stderr.strip())
    body = FRAME.read_bytes()
    uploaded = subprocess.run(
        ["ssh", "id4", "cat > /dev/shm/hud_rect.tmp && mv /dev/shm/hud_rect.tmp /dev/shm/hud_rect.bin"],
        input=body, capture_output=True, timeout=10)
    if uploaded.returncode:
        raise RuntimeError(uploaded.stderr.decode("utf-8", "replace").strip())
    last_sent = text
    log(f"HUD seq={sequence} bytes={len(body)} lyric={text!r}")


def stop(_signum=None, _frame=None):
    global running
    running = False


signal.signal(signal.SIGTERM, stop)
signal.signal(signal.SIGINT, stop)
log("lyric_bridge_start poll=0.8s stale=2.0s pause=2.0s")

try:
    while running:
        cycle = time.monotonic()
        try:
            item, elapsed_ms = fetch()
            now = time.monotonic()
            if item is None:
                if last_sent:
                    send("")
                last_position = None
                last_item = None
                position_still_since = None
                paused = False
            else:
                title = item.get("title")
                title = title.strip() if isinstance(title, str) else ""
                item_id = item.get("id")
                position = item.get("currentPlayPosition")
                item_changed = last_item is not None and item_id != last_item
                jumped_back = (isinstance(position, (int, float)) and
                               isinstance(last_position, (int, float)) and
                               position < last_position - 1500)
                if item_changed or jumped_back:
                    log(f"item/position reset id={item_id} position={position}")
                    paused = False
                    position_still_since = now
                    if last_sent:
                        send("")
                last_item = item_id
                if isinstance(position, (int, float)):
                    if isinstance(last_position, (int, float)) and not item_changed and not jumped_back:
                        if position == last_position:
                            if position_still_since is None:
                                position_still_since = now
                            if not paused and now - position_still_since >= PAUSE_AFTER:
                                paused = True
                                log(f"pause detected position={position}")
                        else:
                            if paused:
                                log(f"playback resumed position={position}")
                            paused = False
                            position_still_since = now
                    else:
                        paused = False
                        position_still_since = now
                    last_position = position
                if paused:
                    if last_sent:
                        log("pause clear HUD lyric")
                        send("")
                elif not title:
                    if last_sent:
                        send("")
                elif title != last_sent:
                    send(title)
                else:
                    log(f"unchanged request_ms={elapsed_ms:.0f} lyric={title!r}")
                last_success = now
        except Exception as error:
            log(f"poll/send error: {error}")
            if time.monotonic() - last_success > STALE_AFTER and last_sent:
                try:
                    send("")
                except Exception as clear_error:
                    log(f"clear error: {clear_error}")
        delay = POLL_INTERVAL - (time.monotonic() - cycle)
        if delay > 0:
            time.sleep(delay)
finally:
    try:
        if last_sent:
            send("")
    except Exception as error:
        log(f"final clear error: {error}")
    log("lyric_bridge_stop")
