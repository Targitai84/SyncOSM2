#!/bin/sh
# SyncOSM launcher for the native map renderer `syncosm`.
#
#   sh run.sh          start syncosm if it is not running yet
#   sh run.sh restart  stop, then start
#   sh run.sh stop     stop
#   sh run.sh fg       run in the foreground (debugging over a shell)
#
# syncosm reads the car position itself (NAV/NTFY_NavLocData) and lives only
# while the page is open: the page sends /api/quit when it closes, and syncosm
# quits by itself if the page stops asking for 20 s. `start` is a no-op for a
# live process; a second instance exits by itself because port 8093 is busy.

BIN_DIR="$(dirname "$0")"
BIN="$BIN_DIR/syncosm"
PIDF="/fs/tmpfs/syncosm.pid"

export LD_LIBRARY_PATH="/proc/boot:/fs/mp/usr/lib:/fs/mp/apps/usr/lib:/fs/mp/lib:/fs/mp/lib/dll:/apps/lib:/apps/usr/lib:/usr/lib:/lib:/lib/dll:/proc/boot:$LD_LIBRARY_PATH"

chmod +x "$BIN" 2>/dev/null

# Logging is off unless "log = 1" is set in syncosm.cfg (the installed one,
# or <usb>/maps/syncosm.cfg, which wins). Value of the last "log =" line.
cfg_log() {
    v=0
    for f in "$BIN_DIR/syncosm.cfg" /fs/usb0/maps/syncosm.cfg /fs/usb1/maps/syncosm.cfg \
             /fs/usb2/maps/syncosm.cfg /fs/usb3/maps/syncosm.cfg; do
        [ -f "$f" ] || continue
        l="$(grep '^[ 	]*log[ 	]*=' "$f" 2>/dev/null | tail -n 1 | sed 's/#.*//; s/.*=//; s/[^0-9]//g')"
        [ -n "$l" ] && v="$l"
    done
    echo "$v"
}
LOG_ON="$(cfg_log)"

# logs go next to the maps: first <usb>/maps, else tmpfs
OUTDIR=/fs/tmpfs
for d in /fs/usb0/maps /fs/usb1/maps /fs/usb2/maps /fs/usb3/maps; do
    if [ -d "$d" ] && [ -w "$d" ]; then OUTDIR="$d"; break; fi
done
# stdout/stderr of syncosm, including loader errors ("unknown symbol",
# "could not load library") that happen before syncosm.log can be opened
if [ "$LOG_ON" = "1" ]; then OUT="$OUTDIR/syncosm.out"; else OUT=/dev/null; fi

# one line into <usb>/maps/syncosm.log (with log = 1); always echoed to
# stdout, which the page shows while the renderer does not answer
note() {
    echo "run.sh: $*"
    if [ "$LOG_ON" = "1" ]; then
        echo "$(date '+%Y-%m-%d %H:%M:%S') run.sh $*" >> "$OUTDIR/syncosm.log" 2>/dev/null
    fi
}

running() {
    [ -f "$PIDF" ] || return 1
    pid="$(cat "$PIDF" 2>/dev/null)"
    [ -n "$pid" ] || return 1
    kill -0 "$pid" 2>/dev/null || return 1
    # the pid may have been reused after a crash: check the command line
    if which pidin >/dev/null 2>&1; then
        pidin ar 2>/dev/null | grep -v grep | grep -q "syncosm" || return 1
    fi
    return 0
}

# SIGTERM lets syncosm unsubscribe from the NAV position stream and free its
# window; kill -9 only if it has not gone after 3 s (syncosm then still
# unsubscribes at its next start).
do_stop() {
    if running; then
        pid="$(cat "$PIDF")"
        note "stop pid $pid"
        kill "$pid" 2>/dev/null
        n=0
        while [ $n -lt 3 ] && kill -0 "$pid" 2>/dev/null; do
            sleep 1
            n=$((n + 1))
        done
        if kill -0 "$pid" 2>/dev/null; then
            note "pid $pid did not stop - kill -9"
            kill -9 "$pid" 2>/dev/null
        fi
    fi
    rm -f "$PIDF"
}

do_start() {
    if running; then
        note "already running, pid $(cat "$PIDF")"
        return 0
    fi
    if [ ! -f "$BIN" ]; then
        note "ERROR: $BIN missing (build it with src\\build.bat)"
        return 1
    fi
    if [ ! -x "$BIN" ]; then
        note "ERROR: $BIN not executable"
        ls -l "$BIN"
        return 1
    fi
    note "start $BIN (output -> $OUT)"
    [ "$LOG_ON" = "1" ] && echo "==== $(date '+%Y-%m-%d %H:%M:%S') start $BIN" >> "$OUT" 2>/dev/null
    "$BIN" >> "$OUT" 2>&1 &
    pid=$!
    echo $pid > "$PIDF"
    sleep 1
    if kill -0 "$pid" 2>/dev/null; then
        note "syncosm running, pid $pid"
    else
        if [ "$LOG_ON" = "1" ]; then
            note "syncosm exited within 1 s - see $OUT"
            tail -n 20 "$OUT" 2>/dev/null
        else
            note "syncosm exited within 1 s - set log = 1 in syncosm.cfg to see why"
        fi
    fi
}

case "$1" in
    stop)    do_stop ;;
    restart) do_stop; do_start ;;
    fg)      SYNCOSM_STDERR=1 exec "$BIN" ;;
    *)       do_start ;;
esac
exit 0
