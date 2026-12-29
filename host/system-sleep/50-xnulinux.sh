#!/bin/sh
# Sleep hook for hosted macOS (xnulinux.service):
# - suspend (s2idle or deep): keep xnulinux.service running! fki.ko's PM
#   notifier parks all XNU CPUs in freezable Linux sleep before
#   freeze_processes() and resumes them seamlessly on PM_POST_SUSPEND. The
#   parked threads drop their migrate_disable() pin so deep suspend can take
#   their CPUs offline (patch 0015). Here we only re-enable deep cpuidle
#   states during suspend for battery savings and disable them again on wake
#   so XNU Mach wakeups stay at ~10 us.
# - hibernate / hybrid-sleep / suspend-then-hibernate: stop xnulinux.service
#   beforehand so dynamic ZONE_MOVABLE memory returns cleanly to Linux, and
#   restart it after resume.
# Notes: docs/setup.md. journalctl -t xnulinux-sleep
FLAG=/run/xnulinux-sleep-stopped
IDLE_FLAG=/run/xnulinux-s2idle-cpuidle

case "$1" in
    pre)
        if ! systemctl is-active -q xnulinux.service; then
            exit 0
        fi
        if [ "$2" = "suspend" ] && [ "$(cat /sys/module/fki/parameters/pause 2>/dev/null)" = Y ]; then
            exit 0	# paused (mac-pause): parked already, the idle states on, and it stays so after the resume
        elif [ "$2" = "suspend" ]; then
            touch "$IDLE_FLAG"
            for f in /sys/devices/system/cpu/cpu*/cpuidle/state[1-9]*/disable; do
                [ -e "$f" ] && echo 0 > "$f" 2>/dev/null || true
            done
            logger -t xnulinux-sleep "keeping xnulinux alive across s2idle (cpuidle re-enabled)"
        else
            touch "$FLAG"
            logger -t xnulinux-sleep "stopping xnulinux before $2"
            if systemctl stop xnulinux.service; then
                logger -t xnulinux-sleep "stopped"
            else
                logger -t xnulinux-sleep "stop FAILED; $2 will likely fail to freeze"
            fi
        fi
        ;;
    post)
        if [ -e "$IDLE_FLAG" ]; then
            rm -f "$IDLE_FLAG"
            CPUS=14
            [ -f /etc/xnulinux.conf ] && . /etc/xnulinux.conf
            XCPUS=$(tr -d '\n' 2>/dev/null < /sys/module/fki/parameters/cpu_list || true)
            if [ -n "$XCPUS" ]; then
                i=0
                OLDIFS=$IFS; IFS=,
                for c in $XCPUS; do
                    [ "$i" -ge "${CPUS:-14}" ] && break
                    for f in /sys/devices/system/cpu/cpu"$c"/cpuidle/state[1-9]*/disable; do
                        [ -e "$f" ] && echo 1 > "$f" 2>/dev/null || true
                    done
                    i=$((i + 1))
                done
                IFS=$OLDIFS
            else	# no cpu_list: Linux CPUs 0 .. CPUS-1, as xnulinux-boot.sh picks them
                c=0
                while [ "$c" -lt "${CPUS:-14}" ]; do
                    for f in /sys/devices/system/cpu/cpu"$c"/cpuidle/state[1-9]*/disable; do
                        [ -e "$f" ] && echo 1 > "$f" 2>/dev/null || true
                    done
                    c=$((c + 1))
                done
            fi
            [ -x /usr/local/sbin/xnulinux-cpuidle ] && /usr/local/sbin/xnulinux-cpuidle	# LPI-1 back on battery
            logger -t xnulinux-sleep "resumed xnulinux after s2idle (cpuidle re-disabled on XNU CPUs)"
        fi
        if [ -e "$FLAG" ]; then
            rm -f "$FLAG"
            logger -t xnulinux-sleep "starting xnulinux after $2"
            systemctl start --no-block xnulinux.service
        fi
        ;;
esac
exit 0
