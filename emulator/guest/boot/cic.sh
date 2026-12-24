# cic.sh -- EMULATOR ONLY.  The one guest boot script: the full CIC stack (layermanager, fake-mtp, fake-otf, fake-eeprom, car HmiMain,
# fake-ch4 with the host key serial channel /dev/ser2 feeding both ch4 and fake-mtp's inject file), plus what the runner asks for.
# The runner (cic run) types `export ...` and then `ksh /etc/cic.sh`.  Variables:
#   CIC_UNIT=1   emulated car unit: first its flash (/mnt/EFS_RO, ...), HDD and network, as the car's starter brings them up
#                (UNIT_FACTORY=1 = first boot of a fresh unit: format the HDD partitions and seed them; NETDELAY = seconds after the HMI
#                launch until the late network part, default 45)
#   CIC_APPS=1   (with CIC_UNIT, `cic run --enable-apps`) the app platform as the installer leaves it on a car: the host's payload disk
#                /dev/hd1 (one tar: cicapps/, cicapps-defaults/, openssh/; emulator/cic/features/apps.py) unpacked into /mnt/hbuser
#                when CIC_APPS_ID differs from the unit's cicapps/etc/payload.id (keep= files only where the unit has none), the
#                one-use entropy pools every boot.  The shim (Plugins/APP, in the image underneath the unit's flash) starts the
#                supervisor at boot as on the car.
#   HMIARGS LMARGS MTPARGS CH4OPTS OTF EEP INJ   passed on to HmiMain, layermanager, fake-mtp, fake-ch4; OTF/EEP start the fakes
# EMULATOR ONLY.  This script erases /dev/fs0p0 (the RAM flash devf-ram creates below).  On the car /dev/fs0p0 is the boot
# loader (CLAUDE.md H1): if the device already exists we are not on a fresh emulator boot, so stop before doing anything.
[ -e /dev/fs0p0 ] && { echo "CIC-ABORT: /dev/fs0p0 exists before devf-ram was started; not the emulator (or second run). Nothing done."; exit 1; }
if [ -n "$CIC_UNIT" ]; then
    # Order and arguments follow the car's starter configuration and runtime dumps.  This part never names /dev/fs0*; it refuses
    # to run where /dev/fs9 already exists (second run).
    [ -e /dev/fs9 ] && { echo "UNIT-ABORT: /dev/fs9 exists; second run. Nothing done."; exit 1; }
    export PATH=/proc/boot:/bin:/usr/bin:/sbin:/usr/sbin:/usr/Hmi/bin:/mnt/EFS_RO/bin:/mnt/EFS_RO/opt/bin
    export LD_LIBRARY_PATH=/proc/boot:/lib:/lib/dll:/usr/lib:/usr/Hmi/otf
    echo UNIT-START
    [ -e /dev/pipe ] || { /sbin/pipe & /usr/bin/waitfor /dev/pipe 5; }    # car: starter process (pipe manager), needed by ksh $(...) and |
    # ---- 1. flash: the car's four flash file systems (/mnt/equalizing, /mnt/EFS_RO, /mnt/HBpersistence, /mnt/logistics; byte copies
    # of the car's partitions 1/3/5/6) in QEMU's two host-backed NV windows (EFS_RO at 0x06000000, the other three at 0x05000000;
    # 256 KiB units) under devf-ram as arrays 9 and 10 (/dev/fs9*, /dev/fsa*: never /dev/fs0*); devf mounts them by their stored
    # names.  EFS_RO is then made read-only (car state: writes need mount -uw / mount -ur).  The IFS's /mnt/EFS_RO (HMI ro data)
    # stays visible underneath (union).
    /sbin/devf-ram -i9 -s0x06000000,32m,,,256k &        # EFS_RO window (devf-ram: one power-of-two chip per array)
    /sbin/devf-ram -i10 -s0x05000000,16m,,,256k &       # equalizing + HBpersistence + logistics window
    /usr/bin/waitfor /dev/fs9p0 20 && echo UNIT-FLASH-UP || echo UNIT-FLASH-NODEV
    i=0; while [ $i -lt 40 ]; do /bin/mount | /mnt/EFS_RO/opt/bin/grep -q " on /mnt/logistics " && /bin/mount | /mnt/EFS_RO/opt/bin/grep -q " on /mnt/EFS_RO " && break; /mnt/EFS_RO/bin/sleep 1; i=$((i+1)); done
    for m in /mnt/equalizing /mnt/EFS_RO /mnt/HBpersistence /mnt/logistics; do      # (the IFS has /mnt/EFS_RO too: ask mount, not the path)
        /bin/mount | /mnt/EFS_RO/opt/bin/grep -q " on $m " && echo "UNIT-FLASH-MOUNTED $m" || echo "UNIT-FLASH-ABSENT $m"
    done
    /bin/mount -ur /mnt/EFS_RO && echo UNIT-FLASH-EFSRO-RO || echo UNIT-FLASH-EFSRO-RO-FAILED
    # ---- 2. HDD (car: devb-eide-hbfpga + srv-hddmgr): devb-eide on the ATA channel with the car's io-blk/cam-disk/fs-qnx6 modules and
    # blk options; six qnx6 partitions hd0t77[.1-.5] mounted at the car's paths, ro/rw as the car's hddmgr config says.  UNIT_FACTORY=1
    # (first boot of a fresh unit only): mkqnx6fs every partition and unpack the profile's seed tar from the slave disk /dev/hd1 first.
    /sbin/devb-eide eide ioport=0x04900000:0x04900206,irq=2 blk cache=8m,vnode=128,delwri=1,marking=none,noatime cam quiet &
    /usr/bin/waitfor /dev/hd0 90 && echo UNIT-HDD-UP || echo UNIT-HDD-NODEV
    if [ -n "$UNIT_FACTORY" ]; then
        for p in hd0t77 hd0t77.1 hd0t77.2 hd0t77.3 hd0t77.4 hd0t77.5; do
            /usr/bin/waitfor /dev/$p 30
            /mnt/EFS_RO/opt/bin/mkqnx6fs -q /dev/$p && echo "UNIT-FACTORY-MKFS $p" || echo "UNIT-FACTORY-MKFS-FAILED $p"
        done
    fi
    HDDOK=1
    while read -r opt dev mp; do      # hddmgr mount lines:  -r|-w -Z -t qnx6 -C {..} /dev/hd0t77.N /mnt/X   (-Z/-C are hddmgr's)
        /usr/bin/waitfor $dev 10
        /bin/mount $opt -t qnx6 $dev $mp && echo "UNIT-HDD-MOUNTED $mp" || { echo "UNIT-HDD-MOUNT-FAILED $mp"; HDDOK=0; }
    done <<EOF
-r /dev/hd0t77 /mnt/hbnavi
-r /dev/hd0t77.1 /mnt/hbcddb
-r /dev/hd0t77.2 /mnt/hbdata
-w /dev/hd0t77.3 /mnt/hbuser
-w /dev/hd0t77.4 /mnt/hbmedia
-w /dev/hd0t77.5 /mnt/hbdebug
EOF
    if [ -n "$UNIT_FACTORY" ] && [ -e /dev/hd1 ]; then     # profile seed: one tar on the slave disk (built by the host, first boot only)
        for d in hbdata; do /bin/mount -uw /mnt/$d; done
        cd /mnt && /mnt/EFS_RO/opt/bin/tar -xf /dev/hd1 && echo UNIT-FACTORY-SEEDED || echo UNIT-FACTORY-SEED-FAILED
        cd /
        for d in hbdata; do /bin/mount -ur /mnt/$d; done
    fi
    if [ -n "$UNIT_FACTORY" ]; then
        /bin/sync
        [ $HDDOK = 1 ] && echo UNIT-FACTORY-DONE || echo "UNIT-FACTORY-FAILED (HDD partitions not mountable after mkqnx6fs)"
    fi
    if [ -n "$CIC_APPS" ]; then
        # --- the app platform (EMULATOR ONLY): the payload disk into the unit's HDD (/mnt/hbuser, rw) ---
        H=/mnt/hbuser; TAR=/mnt/EFS_RO/opt/bin/tar
        /usr/bin/waitfor /dev/hd1 10
        cd $H
        if [ "$(/bin/cat $H/cicapps/etc/payload.id 2>/dev/null)" = "$CIC_APPS_ID" ]; then
            $TAR -xmf /dev/hd1 cicapps/entropy && echo APPS-POOLS
        else
            $TAR -xmf /dev/hd1 && echo APPS-UNPACKED
            for f in cicapps-defaults/apps/*/*; do
                [ -f "$f" ] || continue
                t=cicapps/${f#cicapps-defaults/}; [ -e "$t" ] || /bin/cp "$f" "$t"
            done
            echo "$CIC_APPS_ID" > $H/cicapps/etc/payload.id
        fi
        # an app left out of this run that an earlier one installed: undeclare it (its settings stay)
        for n in $CIC_APPS_OUT; do [ -f $H/cicapps/apps/$n/app.conf ] && /usr/bin/rm $H/cicapps/apps/$n/app.conf; done
        cd /
        /bin/sync
        echo APPS-STAGED
    fi
    # ---- 3. network (early part): io-net + tcpip + NIC (car: io-net, then mount devn-*.so), lo0 ----
    /sbin/io-net -v -ptcpip-v4 forward &
    /usr/bin/waitfor /dev/io-net/ip0 10
    /bin/mount -T io-net -o ioport=0x04800000,irq=1 /lib/dll/devn-smc9000.so && echo UNIT-NET-NIC || echo UNIT-NET-NIC-FAILED
    /sbin/ifconfig lo0 127.0.0.1
    /usr/sbin/unit-trip &                             # tripwires (emulator only, unit-trip.c): EFS_RO rw windows (5 ms poll), coding-store writes
fi
# ---- the HMI stack (its own shell, so its environment stays out of the unit's late network part) ----
(
export PATH=/proc/boot:/bin:/usr/bin:/usr/Hmi/bin
export LD_LIBRARY_PATH=/proc/boot:/lib:/usr/lib:/usr/Hmi/otf
export MALLOC_MMAP_NOZERO=1 SYSNAME=nto TERM=vt100
echo CIC-START
/proc/boot/slogger -s128 &
/usr/bin/qidle &          # idle hook executing sleep, so an idle guest does not hold a host core at 100 % (emulator/guest/drivers/qidle.c)
/usr/bin/waitfor /dev/slog 10
/proc/boot/io-display -c /etc/system/config/display.conf -dvid=0x126f,did=0x0501
/usr/bin/waitfor /dev/io-display 10
/proc/boot/layermanager -c /etc/layermanager.cfg $LMARGS &
/usr/bin/waitfor /dev/layermanager 40
echo M4-LM-RC=$?
[ -n "$OTF" ] && { /usr/bin/fake-otf & /usr/bin/waitfor /dev/BMWOTFagent 10; }
/usr/bin/fake-mtp $MTPARGS -l /dev/shmem/mtp.log &
/usr/bin/waitfor /dev/name/local/mtp00-out 10
/usr/bin/waitfor /dev/name/local/mtp00-in 10
echo M4-MTP-UP
/usr/bin/fake-moip -l /dev/shmem/moip.log &        # emulator MOIP 1.2 + diagnostic gateway (guest-local TCP 10200)
/sbin/devf-ram -i0 -s0,12m &      # -i0: array 0 even when an emulated unit's flash arrays (fs9, fsa) exist
/usr/bin/waitfor /dev/fs0p0 10
/usr/bin/flashctl -p /dev/fs0p0 -e -f -n /hbp -m
echo M4-RAMFS-RC=$?
/bin/mkdir /hbp/rw /hbp/rw/RHMI-Cache /hbp/coding
/bin/cp /etc/coding/* /hbp/coding/
/bin/cp -R /etc/hmirw/. /hbp/rw/ && echo M4-RW-SEEDED
[ -n "$EEP" ] && { /usr/bin/fake-eeprom -l /dev/shmem/eeprom.log & /usr/bin/waitfor /dev/eeprom 10; CPARG=-cp=/dev/eeprom/Coding/Cod_Master; }
if [ -n "$CIC_UNIT" ] && [ -x /usr/bin/dev-videoctrl ]; then
    /usr/bin/dev-videoctrl -v -c /etc/videoctrl-L6.cfg &     # the car's own, as srv-starter starts it
    /usr/bin/waitfor /dev/videoctrl 10
    /usr/bin/fake-root &                              # emulator: Root's video displayable
    /usr/bin/dev-dspipc &                             # the car's dev-dspipc + video DSP: emulator stand-in
    /usr/bin/waitfor /dev/dspipc/dm642.0/ctrl 10
fi
/usr/Hmi/bin/HmiMain -c=MTP,mtp00-out,mtp00-in -ro=/usr/Hmi/data/ro -rw=/hbp/rw ${CPARG:--cp=/hbp/coding} -mp=11 -p1=11 -z=2 -p5=9 $HMIARGS &
echo HMIPID=$!
/usr/bin/fake-ch4 -S /dev/ser2 -M ${INJ:-/dev/shmem/inj} $CH4OPTS &
/usr/bin/waitfor /dev/ipc/ioc/ch4 10
echo CIC-CH4-UP
echo M4-HMI-LAUNCHED
)
if [ -n "$CIC_UNIT" ]; then
    # ---- 4. late, as on the car (NETINIT ~24 s after HMIReady; here NETDELAY s after the HMI launch): the car's own netinit script
    # (if_up, dhcp.client alias, nfm-autoip), devc-pty, inetd (the car's inetd.conf) ----
    ( /mnt/EFS_RO/bin/sleep ${NETDELAY:-45}
      ksh /EFS_RO/netinit.sh -i en0 -d -a 169.254.199.99
      i=0; while [ $i -lt 30 ]; do /sbin/ifconfig en0 | /mnt/EFS_RO/opt/bin/grep -q 169.254.199.99 && break; /mnt/EFS_RO/bin/sleep 1; i=$((i+1)); done
      # EMULATOR: QEMU's user network answers DHCP (the car's link has none), dhcp.client takes 169.254.199.100 and nfm-autoip does not
      # add the car's 169.254.199.99 then; the car ends with 0.0.0.0 + alias .99.  Add the alias the car ends up with.
      /sbin/ifconfig en0 | /mnt/EFS_RO/opt/bin/grep -q 169.254.199.99 || { /sbin/ifconfig en0 169.254.199.99 netmask 255.255.0.0 alias; echo UNIT-NET-EN0-ALIAS-ADDED; }
      /sbin/ifconfig en0 | /mnt/EFS_RO/opt/bin/grep -q 169.254.199.99 && echo UNIT-NET-EN0-UP || echo UNIT-NET-EN0-NOADDR
      /sbin/devc-pty &
      /usr/bin/waitfor /dev/ptyp0 10
      /usr/bin/inetd &
      /sbin/io-usb -dohci ioport=0x13e40000,irq=4,dis_sf -dehci ioport=0x04a00000,irq=5 &     # the car's (there on PCI: -dohci pindex=0,dis_sf,... -dehci pindex=0)
      /usr/bin/waitfor /dev/io-usb/io-usb 10
      /mnt/EFS_RO/bin/sleep 3
      echo UNIT-INETD-UP ) &
fi
