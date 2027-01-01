#!/bin/sh
# Restart only the native QtCar receiver-only supervisor, with the PipeWire client
# environment inherited by each replacement source. No global group changes.
set -eu
# timeout/nohup use the exported environment rather than the shell's lookup
# path; make sure /sbin (chpst) is explicitly present.
PATH=/sbin:/usr/sbin:/bin:/usr/bin${PATH:+:$PATH}
export PATH
base=/tmp/allplay-tesla
[ "$(id -u)" = 0 ] || exit 1

# Only the observer uses the SSH terminal. The restart owns a separate session
# and writes directly to a regular file, even after the observer disappears.
case ${1-} in
    --restart-log="$base"/.restart_media.??????)
        tmp=${1#--restart-log=}
        shift
        ;;
    *)
        tmp=$(mktemp "$base/.restart_media.XXXXXX")
        exec 3<"$tmp"
        # Lock the deployment directory for this run only. Do not pass the
        # lock to rootd or the long-lived supervisor.
        setsid -f -w flock -n -o -E 75 "$base" /bin/sh "$0" "--restart-log=$tmp" "$@" \
            </dev/null >>"$tmp" 2>&1 3<&- &
        observer=$!
        while command kill -0 "$observer" 2>/dev/null; do
            cat <&3 || break
            sleep 0.1
        done
        rc=0
        wait "$observer" || rc=$?
        cat <&3 || :
        rm -f "$tmp"
        if [ "$rc" = 75 ]; then echo "Bm Carplay restart already in progress" >&2; fi
        exit "$rc"
        ;;
esac

log=$base/restart_media.log
if [ -d "$log" ] || [ -L "$log" ] || ! mv -f "$tmp" "$log"; then
    rm -f "$tmp"
fi
trap 'status=$?; echo "restart_media exit=$status"; exit "$status"' EXIT
cd "$base/bin"

# Refuse a mismatched packaged target before touching a running instance.
# Legacy developer builds without a versioned manifest keep their own path.
verify_host_lib() {
    record=$(awk -v name="/$1.so." 'index($6,name) {
        if (NF != 6 || (path && (path!=$6 || inode!=$5))) { bad=1; exit }
        path=$6; inode=$5
    } END { if (bad || !path || !inode) exit 1; print inode,path }' "/proc/$qt_host/maps") || return 1
    file=${record#* }
    [ "$(stat -Lc %i "$file")" = "${record%% *}" ] || return 1
    expected=$(sed -n "s/^ALLPLAY_QTCAR_${2}_BUILD_ID=//p" "$manifest")
    [ "${#expected}" = 40 ] || return 1
    case "$expected" in *[!a-f0-9]*) return 1;; esac
    header=$(od -An -v -tx1 -N65536 "$file" | tr -d ' \n')
    case "$header" in 7f454c460201*040000001400000003000000474e5500"$expected"*) return 0;; esac
    return 1
}
if [ -d "$base/compatibility" ]; then
    grep -qi 'model name.*Intel.*Atom' /proc/cpuinfo || { echo "Intel Atom MCU2 required"; exit 1; }
    fw=$(cat /etc/customer-version)
    case "$fw" in 2026.26.200.11|2026.2.11) ;; *) echo "Unknown QtCar target"; exit 1;; esac
    manifest="$base/compatibility/$fw/qtcar.buildids"
    qt_host=$(cat /run/service/qtcar/qtcar.pid)
    case "$qt_host" in ''|*[!0-9]*) exit 1;; esac
    [ -f "$manifest" ] && verify_host_lib libQtCarGUI GUI &&
        verify_host_lib libQtCarUIFramework FRAMEWORK && verify_host_lib libQtCore QTCORE &&
        [ "$qt_host" = "$(cat /run/service/qtcar/qtcar.pid)" ] ||
        { echo "QtCar Build IDs incompatible or unavailable. Keeping existing services."; exit 1; }
fi
# A USB-triggered run comes from udev without sshd's inherited XPin exception.
# Allow the Bm Carplay binaries before launching them.
if [ -x /usr/bin/xpin ] && [ -e /sys/kernel/security/xpin/control ]; then
    for xpin_bin in allplay-usb allplay-updater allplay-rootd allplay-btbridge carplay-supervisor carplay-allplay carplay-view; do
        [ -e "$base/bin/$xpin_bin" ] && /usr/bin/xpin exceptions add -i "$base/bin/$xpin_bin" || :
    done
fi
exe_matches() {
    case "$(readlink "/proc/$1/exe" 2>/dev/null)" in
        "$2"|"$2 (deleted)") return 0 ;;
        /tmp/.allplay-updates/candidate/"${2#"$base"/}"|/tmp/.allplay-updates/previous/"${2#"$base"/}") return 0 ;;
    esac
    return 1
}
# Keep diagnostics available even when the rest of the release cannot start.
echo "Starting Bm Carplay USB diagnostics"
./allplay-usb --background || echo "WARNING: USB diagnostics failed to start" >&2

# Restore the PPID-1 whitelist in the factory runmode helper. The helper kills
# every PPID-1 process it does not recognize at runlevel changes; after a
# reboot its in-memory bind mount is gone, so patch orphaned_pids() here on
# every deployment. Optional arguments are extra process names as shown by ps comm.
patch_runmode_helper() (
    LC_ALL=C
    filter='($2 !~ /^(allplay-rootd|allplay-btbridg|allplay-updater|carplay-supervi|carplay-view|carplay-allplay)$/)'
    for name in "$@"; do
        case "$name" in
            ''|*[!A-Za-z0-9_.+-]*)
                printf 'Invalid whitelist process name: %s\n' "$name" >&2
                exit 2 ;;
        esac
        filter="$filter && \$2 != \"$name\""
    done
    extended="$filter"' && $2 != "'
    filter="$filter"' {print $1; found=1} END {exit !found}'

    helper=${ALLPLAY_RUNMODE_HELPER:-/sbin/runmode_helper}
    [ -f "$helper" ] || {
        echo "WARNING: $helper missing; PPID-1 whitelist not applied" >&2
        return 0
    }
    # An existing installation can have additional local exceptions. An
    # update that already has every requested entry must leave them intact.
    if grep -Fq -e "$filter" -e "$extended" "$helper"; then
        echo "runmode_helper: Bm Carplay whitelist already present"
        return 0
    fi
    # The current helper may still be bound to a previous temporary file.
    tmp=$(mktemp /tmp/runmode_helper.XXXXXX) || return 0
    trap 'rm -f "$tmp"' EXIT
    awk -v filter="$filter" '
        /^orphaned_pids \(\)/ {
            print
            print "{ "
            print "    ps --ppid 1 -o pid=,comm= | grep -v runsvdir | awk \047" filter "\047"
            print "}"
            skip = 1
            next
        }
        skip && /^}/ { skip = 0; next }
        skip { next }
        { print }
    ' "$helper" > "$tmp" || return 0
    if ! grep -Fq "$filter" "$tmp"; then
        echo "WARNING: could not patch orphaned_pids() in $helper" >&2
        return 0
    fi
    chmod 755 "$tmp"
    if mountpoint -q "$helper" 2>/dev/null; then
        cat "$tmp" > "$helper" || {
            echo "WARNING: could not update $helper" >&2
            return 0
        }
    else
        mount --bind "$tmp" "$helper" || {
            echo "WARNING: could not bind-mount $helper" >&2
            return 0
        }
    fi
    echo "runmode_helper: installed Bm Carplay whitelist in orphaned_pids()"
)
# The USB task is already running even when media preflight fails.
patch_runmode_helper allplay-usb "$@"

for program in carplay-allplay carplay-view carplay-supervisor allplay-rootd allplay-btbridge; do
    [ -x "./$program" ] || { echo "Missing or non-executable $program" >&2; exit 1; }
done
# A release copied or extracted on a build host can carry that host's uid.
# Rootd copies this tree into the AppBox overlay and expects it root-owned,
# while the receiver runs as tesla and creates its state in phone-state/.
chown -R 0:0 "$base"
state_dir=$base/phone-state
mkdir -p "$state_dir"
chown -R tesla:tesla "$state_dir"
chmod 700 "$state_dir"
export PIPEWIRE_RUNTIME_DIR=/var/run/pipewire PIPEWIRE_CONFIG_NAME=client.conf
user=tesla:tesla:pipewire:audio
# Verify access before interrupting an existing session. Older Intel firmware uses
# native audiod only (no PipeWire client), so the PipeWire sink check is optional.
if [ -x /usr/bin/pw-cli ]; then
    timeout 4 /sbin/chpst -u "$user" /usr/bin/pw-cli ls Node | grep -F 'node.name = "mediaserver"' >/dev/null ||
        { echo "No accessible PipeWire mediaserver sink" >&2; exit 1; }
fi
timeout 4 /sbin/chpst -u "$user" /usr/bin/audioctl stream-dump | grep -qx 'ok' ||
    { echo "Cannot read native audiod stream state" >&2; exit 1; }

# Only replace a stale updater after permissions and audio preflight
# are ready. Leave an identical process (including launch checks) alone.
if [ -x ./allplay-updater ]; then
    updater_running=false
    for pid in $(pgrep -x allplay-updater 2>/dev/null || :); do
        exe_matches "$pid" "$base/bin/allplay-updater" || continue
        if cmp -s "/proc/$pid/exe" ./allplay-updater; then
            updater_running=true
            continue
        fi
        kill -TERM "$pid" 2>/dev/null || :
        for attempt in 1 2 3 4 5 6 7 8 9 10; do
            exe_matches "$pid" "$base/bin/allplay-updater" || break
            sleep 0.1
        done
        if exe_matches "$pid" "$base/bin/allplay-updater"; then
            echo "WARNING: Previous updater is still running" >&2
            updater_running=true
        fi
    done
    if [ "$updater_running" = false ]; then
        nohup ./allplay-updater >>"$base/updater.log" 2>&1 </dev/null &
    fi
fi

# Intel Atom cars have no kernel Bluetooth/BlueZ; allplay-btbridge exposes the
# native Synergy/BSA controller as org.bluez for rootd. Stop an older bridge
# before replacing it. bsadg needs its kafel sandbox widened for UIPC data.
bridge_pid=$(cat "$base/btbridge.pid" 2>/dev/null || :)
if [ -n "$bridge_pid" ] && exe_matches "$bridge_pid" "$base/bin/allplay-btbridge"; then
    kill -TERM "$bridge_pid" || :
fi
for pid in $(pgrep -x allplay-btbridg 2>/dev/null || :); do
    case "$(readlink "/proc/$pid/exe" 2>/dev/null)" in
        "$base/bin/allplay-btbridge"|"$base/bin/allplay-btbridge (deleted)")
            kill -TERM "$pid" 2>/dev/null || : ;;
    esac
done
rm -f /run/allplay-btbridge.ready
if [ -f "$base/bsa-dg-overlay.sh" ]; then
    /bin/sh "$base/bsa-dg-overlay.sh" apply >>"$base/btbridge.log" 2>&1 ||
        echo "WARNING: bsa_server kafel overlay failed" >&2
fi
# The factory system bus policy denies owning org.bluez. Add a root-owned
# policy through the writable system-local.conf path and reload the daemon.
local_conf=/etc/dbus-1/system-local.conf
if [ -f "$local_conf" ] && ! grep -Fq 'allplay-bluez' "$local_conf" 2>/dev/null; then
    cfg="$base/dbus-system-local.conf"
    if awk '
        /<\/busconfig>/ && !done {
            print "  <!-- allplay-bluez -->"
            print "  <policy user=\"root\">"
            print "    <allow own=\"org.bluez\"/>"
            print "    <allow send_destination=\"org.bluez\"/>"
            print "    <allow receive_sender=\"org.bluez\"/>"
            print "  </policy>"
            print "  <policy context=\"default\">"
            print "    <allow send_destination=\"org.bluez\"/>"
            print "    <allow receive_sender=\"org.bluez\"/>"
            print "  </policy>"
            done = 1
        }
        { print }
    ' "$local_conf" > "$cfg" && chmod 644 "$cfg" &&
        mount --bind "$cfg" "$local_conf"; then
        dbus-send --system --print-reply --dest=org.freedesktop.DBus / \
            org.freedesktop.DBus.ReloadConfig >/dev/null 2>&1 || {
            for dbus_pid in $(pgrep -x dbus-daemon 2>/dev/null || :); do
                case "$(tr '\000' ' ' <"/proc/$dbus_pid/cmdline" 2>/dev/null)" in
                    *--system*) kill -HUP "$dbus_pid" 2>/dev/null || : ;;
                esac
            done
        }
        echo "D-Bus policy: org.bluez ownership allowed for root"
    else
        echo "WARNING: could not install org.bluez D-Bus policy" >&2
    fi
fi
nohup ./allplay-btbridge >>"$base/btbridge.log" 2>&1 </dev/null &
bridge=$!
echo "$bridge" >"$base/btbridge.pid"
n=0
while [ "$n" -lt 80 ] && kill -0 "$bridge" 2>/dev/null; do
    [ -f /run/allplay-btbridge.ready ] && break
    sleep 0.1
    n=$((n+1))
done
if [ -f /run/allplay-btbridge.ready ]; then
    echo "Bm Carplay btbridge=$bridge"
else
    echo "WARNING: Bluetooth bridge not ready; continuing without org.bluez" >&2
fi

# Root-only settings backend: Bluetooth advertising and the car hotspot.
# carplay-view (tesla) sends to /run/allplay-rootd.sock.  It is deliberately
# left running after this script exits, so add its comm to the PPID-1 cleanup
# whitelist used by runmode_helper.
qtcar_plugin_same=0
if cmp -s "$base/apps/AllPlayView/libAllPlayView.so" /usr/tesla/UI/apps/AllPlayView/libAllPlayView.so; then
    qtcar_plugin_same=1
fi
rootd_pid=$(pgrep -x allplay-rootd 2>/dev/null | head -1 || :)
if [ -n "$rootd_pid" ]; then
    exe_matches "$rootd_pid" "$base/bin/allplay-rootd" || exit 1
    kill -TERM "$rootd_pid"
    n=0
    while kill -0 "$rootd_pid" 2>/dev/null; do
        n=$((n+1))
        [ "$n" -lt 50 ] || { echo "allplay-rootd did not exit" >&2; exit 1; }
        sleep 0.1
    done
fi
rm -f /run/allplay-rootd.sock
nohup ./allplay-rootd >>"$base/rootd.log" 2>&1 </dev/null &
rootd=$!
echo "$rootd" >"$base/rootd.pid"
n=0
while [ "$n" -lt 50 ] && kill -0 "$rootd" 2>/dev/null; do
    [ -S /run/allplay-rootd.sock ] && break
    sleep 0.1
    n=$((n+1))
done
[ -S /run/allplay-rootd.sock ] ||
    { echo "allplay-rootd failed. See $base/rootd.log" >&2; exit 1; }
echo "Bm Carplay rootd=$rootd"

# rootd refreshes /usr/tesla/UI/apps/AllPlayView from $base/apps/AllPlayView
# on startup.  Wait until the new plugin is in place: QtCar only loads it when
# the process starts, and restarting before the copy would load the old file.
n=0
while [ "$n" -lt 50 ]; do
    cmp -s "$base/apps/AllPlayView/libAllPlayView.so" \
        /usr/tesla/UI/apps/AllPlayView/libAllPlayView.so && break
    sleep 0.1
    n=$((n+1))
done
cmp -s "$base/apps/AllPlayView/libAllPlayView.so" \
    /usr/tesla/UI/apps/AllPlayView/libAllPlayView.so ||
    { echo "AllPlayView plugin was not refreshed" >&2; exit 1; }

# Stop the previous stack even if the supervisor exited first and left an
# orphaned receiver behind; otherwise every retry refuses to start.
stuck_d() {
    [ "$(awk '/^State:/{print $2}' "/proc/$1/status" 2>/dev/null)" = D ]
}
for pid in $(pgrep -x carplay-allplay || :); do
    exe_matches "$pid" "$base/bin/carplay-allplay" || continue
    if stuck_d "$pid"; then
        echo "WARNING: previous receiver $pid is stuck in kernel D state; continuing" >&2
        continue
    fi
    kill -TERM "$pid" 2>/dev/null || :
done
for pid in $(pgrep -x carplay-supervi || :); do
    exe_matches "$pid" "$base/bin/carplay-supervisor" || continue
    stuck_d "$pid" && continue
    kill -TERM "$pid" 2>/dev/null || :
done
n=0
while [ "$n" -lt 60 ]; do
    alive=0
    for pid in $(pgrep -x carplay-allplay || :) $(pgrep -x carplay-view || :) \
               $(pgrep -x carplay-supervi || :); do
        if ! exe_matches "$pid" "$base/bin/carplay-allplay" &&
           ! exe_matches "$pid" "$base/bin/carplay-view" &&
           ! exe_matches "$pid" "$base/bin/carplay-supervisor"; then
            continue
        fi
        stuck_d "$pid" && continue
        alive=1
        break
    done
    [ "$alive" = 0 ] && break
    n=$((n+1))
    sleep 0.1
done
[ "$alive" = 0 ] || { echo "Previous Bm Carplay workers did not exit" >&2; exit 1; }
if [ -z "${LIBVA_DRIVER_NAME+x}" ]; then
    drm_driver=$(readlink /sys/class/drm/renderD128/device/driver 2>/dev/null || :)
    case ${drm_driver##*/} in
        i915) LIBVA_DRIVER_NAME=i965 ;;
        *) LIBVA_DRIVER_NAME= ;;
    esac
fi
set -- /sbin/chpst -u "$user" /usr/bin/env -i PATH=/bin:/sbin:/usr/bin:/usr/sbin \
    HOME=/home/tesla DISPLAY=:0.0 TMPDIR=/tmp ALLPLAY_COMPACT_PIPE=1 ALLPLAY_PIXEL_565=1 PIPEWIRE_RUNTIME_DIR="$PIPEWIRE_RUNTIME_DIR" \
    PIPEWIRE_CONFIG_NAME="$PIPEWIRE_CONFIG_NAME" ALLPLAY_MIC="${ALLPLAY_MIC-on}" \
    ALLPLAY_COLOR="${ALLPLAY_COLOR-auto}" ALLPLAY_XSHM="${ALLPLAY_XSHM-1}" ALLPLAY_DRI3="${ALLPLAY_DRI3-auto}" \
    ALLPLAY_DRI3_OVERLAP="${ALLPLAY_DRI3_OVERLAP-auto}" ALLPLAY_CHROMA="${ALLPLAY_CHROMA-auto}" \
    ALLPLAY_WIRED="${ALLPLAY_WIRED-0}" ALLPLAY_MEDIA_CARD="${ALLPLAY_MEDIA_CARD-0}" \
    ALLPLAY_VA_DOUBLE="${ALLPLAY_VA_DOUBLE-0}" ALLPLAY_AUDIO_RESEND="${ALLPLAY_AUDIO_RESEND-1}" \
    ALLPLAY_SHARED_FRAMES="${ALLPLAY_SHARED_FRAMES-1}" ALLPLAY_PACING="${ALLPLAY_PACING-on}"
for opt in ALLPLAY_SPEED ALLPLAY_ASSIST_LABEL ALLPLAY_VOICE_RECOVERY ALLPLAY_ATOM_AEC; do
    eval "val=\${$opt+set}"
    if [ -n "$val" ]; then
        eval "set -- \"\$@\" \"$opt=\$$opt\""
    fi
done
if [ -n "$LIBVA_DRIVER_NAME" ]; then
    set -- "$@" "LIBVA_DRIVER_NAME=$LIBVA_DRIVER_NAME"
fi
nohup "$@" ./carplay-supervisor --allplay --qtcar-native </dev/null >"$base/workers" 2>>"$base/supervisor.log" &
supervisor=$!
echo "$supervisor" >"$base/supervisor.pid"
n=0
while [ "$n" -lt 300 ] && kill -0 "$supervisor" 2>/dev/null; do
    sleep 0.1
    n=$((n+1))
    read -r rx view gen <"$base/workers" || continue
    [ "$rx" -gt 0 ] && [ "$view" -gt 0 ] || continue
    if [ "$(readlink "/proc/$rx/exe")" = "$base/bin/carplay-allplay" ] &&
        [ "$(readlink "/proc/$view/exe")" = "$base/bin/carplay-view" ] &&
        ss -ltn | grep -q ':7000 '; then
        echo "Bm Carplay supervisor=$supervisor source=$rx view=$view"
        # QtCar keeps its libAllPlayView.so mapping for its whole lifetime.
        need_qtcar_restart=1
        case ${ALLPLAY_RESTART_QTCAR:-auto} in
            1|yes|true|always) need_qtcar_restart=1 ;;
            0|no|false|never) need_qtcar_restart=0 ;;
            *)
                if [ "$qtcar_plugin_same" = 1 ]; then
                    qtcar_pid=$(cat /run/service/qtcar/qtcar.pid 2>/dev/null || :)
                    # An unreadable or empty maps file cannot rule out a stale mapping.
                    if [ -n "$qtcar_pid" ] && awk '
                        index($0, "/libAllPlayView.so (deleted)") { stale = 1 }
                        END { exit (NR == 0 || stale) }
                    ' "/proc/$qtcar_pid/maps" 2>/dev/null; then
                        need_qtcar_restart=0
                    fi
                fi
                ;;
        esac
        if [ "$need_qtcar_restart" = 1 ]; then
            sv -w 60 restart qtcar
            echo "Restarting QtCar to load the refreshed AllPlayView plugin"
        else
            echo "Skipping QtCar restart (ALLPLAY_RESTART_QTCAR=${ALLPLAY_RESTART_QTCAR:-auto})"
        fi
        exit 0
    fi
done
echo "Bm Carplay startup failed. See $base/supervisor.log" >&2
exit 1
