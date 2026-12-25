#!/system/bin/sh
# ============================================================================
#  NH loader  (kernel @@RELEASE@@)  --  double-flash safe
#
#  usage:
#    sh nh_loader_safe.sh            load (does nothing if already loaded)
#    sh nh_loader_safe.sh --status   show state
#    sh nh_loader_safe.sh --unload   unload the module (rmmod)
#    sh nh_loader_safe.sh --reload   unload, then load
#    sh nh_loader_safe.sh --force    load even if uname -r != expected
#
#  What was wrong with the old 4.14.186.sh:
#    * when insmod failed it did:  sleep 20 ; reboot
#      A second run ALWAYS fails insmod ("File exists", the module is
#      already loaded) -> so running the script twice = forced reboot.
#      If it is auto-started at boot that turns into a boot loop.
#    * it never checked whether the module was already loaded
#    * it left /data/nh.ko behind when insmod failed
#
#  This loader never reboots. A second run just says "already loaded".
# ============================================================================

MODNAME='@@MODNAME@@'
EXPECTED='@@RELEASE@@'
BASE=/data/local/tmp
STATE="$BASE/.nh_loader_state"
KO="$BASE/.nh_module.ko"
BANNER='NH Driver | Loaded Successfully'

FORCE=0
MODE=load

for a in "$@"; do
    case "$a" in
        --force|-f) FORCE=1 ;;
        --status|-s) MODE=status ;;
        --unload|-u) MODE=unload ;;
        --reload|-r) MODE=reload ;;
        --help|-h)
            echo "usage: sh $0 [--status|--unload|--reload|--force]"
            exit 0 ;;
        *) echo "unknown option: $a"; exit 2 ;;
    esac
done

if [ "$(id -u)" != "0" ]; then
    echo "root is required:  su -c 'sh $0'"
    exit 1
fi

# ---------------------------------------------------------------------------
# state inspection
# ---------------------------------------------------------------------------
is_loaded() {
    [ -r /proc/modules ] && grep -q "^$MODNAME " /proc/modules && return 0
    [ -d "/sys/module/$MODNAME" ] && return 0
    return 1
}

find_node() {
    # 1) node recorded by a previous successful load
    if [ -f "$STATE" ]; then
        n=$(sed -n 's/^NODE=//p' "$STATE" 2>/dev/null | head -n 1)
        if [ -n "$n" ] && [ -c "/dev/$n" ]; then
            echo "/dev/$n"
            return 0
        fi
    fi
    # 2) scan: 6 random chars from the same alphabet the module uses,
    #    0600 root:root, size 0, and registered in /proc/devices
    for f in /dev/*; do
        [ -c "$f" ] || continue
        nm=${f##*/}
        [ ${#nm} -eq 6 ] || continue
        case "$nm" in
            *[!ABCDEFGNY]*) continue ;;
        esac
        set -- $(stat -c '%a %u %g %s' "$f" 2>/dev/null)
        [ "${1:-}" = "600" ] && [ "${2:-}" = "0" ] && \
        [ "${3:-}" = "0" ] && [ "${4:-}" = "0" ] || continue
        if [ -r /proc/devices ] && \
           ! grep -q "[[:space:]]$nm\$" /proc/devices 2>/dev/null; then
            continue
        fi
        echo "$f"
        return 0
    done
    return 1
}

show_status() {
    echo "kernel   : $(uname -r)"
    echo "module   : $MODNAME   (built for $EXPECTED)"
    if is_loaded; then
        echo "state    : LOADED (listed in /proc/modules)"
    else
        echo "state    : not listed in /proc/modules"
    fi
    n=$(find_node)
    if [ -n "$n" ]; then
        echo "node     : $n"
        ls -l "$n" 2>/dev/null
    else
        echo "node     : none"
    fi
}

do_unload() {
    if ! is_loaded; then
        echo "not loaded - nothing to unload."
        rm -f "$STATE"
        return 0
    fi
    err=$(rmmod "$MODNAME" 2>&1)
    if [ $? -ne 0 ]; then
        echo "rmmod failed: $err"
        return 1
    fi
    sleep 1
    if is_loaded; then
        echo "module is still present after rmmod."
        return 1
    fi
    rm -f "$STATE"
    echo "unloaded."
    return 0
}

do_load() {
    if is_loaded; then
        n=$(find_node)
        echo "already loaded ($MODNAME is in the kernel) - nothing to do."
        [ -n "$n" ] && echo "node: $n"
        return 0
    fi
    n=$(find_node)
    if [ -n "$n" ]; then
        echo "already loaded (device node $n exists) - not loading a second copy."
        return 0
    fi

    rel=$(uname -r 2>/dev/null)
    if [ "$rel" != "$EXPECTED" ] && [ "$FORCE" != "1" ]; then
        echo "kernel mismatch - not loading:"
        echo "  running kernel  : $rel"
        echo "  module built for: $EXPECTED"
        echo "  (use --force to try anyway)"
        return 2
    fi

    rm -f "$KO"
    base64 -d > "$KO" <<'NH_MODULE_EOF'
@@B64@@
NH_MODULE_EOF

    if [ ! -s "$KO" ]; then
        echo "failed to decode the embedded module."
        rm -f "$KO"
        return 1
    fi

    err=$(insmod "$KO" 2>&1)
    rc=$?
    rm -f "$KO"

    if [ $rc -ne 0 ]; then
        case "$err" in
            *"File exists"*)
                echo "already loaded (insmod: File exists)."
                return 0 ;;
        esac
        echo "insmod failed: $err"
        case "$err" in
            *"Exec format error"*)
                echo "  -> vermagic mismatch: module is for $EXPECTED, running $rel" ;;
            *"Invalid argument"*)
                echo "  -> modversions (Module.symvers CRC) or config mismatch" ;;
            *"permitted"*|*"denied"*)
                echo "  -> kernel rejected the module (signature / SELinux / KernelSU policy)" ;;
        esac
        echo "nothing was changed; the device was NOT rebooted."
        return 1
    fi

    # the node is created synchronously by insmod, but wait a moment anyway
    i=0
    n=""
    while [ $i -lt 5 ]; do
        n=$(find_node)
        [ -n "$n" ] && break
        sleep 1
        i=$((i + 1))
    done

    if [ -z "$n" ]; then
        echo "module loaded, but no 6-char device node showed up in /dev."
        return 1
    fi

    chmod 600 "$n" 2>/dev/null
    chown 0:0 "$n" 2>/dev/null
    echo "NODE=${n##*/}" > "$STATE"

    echo "$BANNER"
    echo "node: $n"
    return 0
}

case "$MODE" in
    status) show_status ;;
    unload) do_unload ;;
    reload) do_unload && do_load ;;
    load)   do_load ;;
esac
exit $?
