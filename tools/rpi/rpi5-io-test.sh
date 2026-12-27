#!/bin/sh
# Check random numbers, ADC, the power LED and the pulls of a header pin.
# usage: rpi5-io-test.sh [gpio]     run as root, nothing may be connected to
#                                   the pin, default 17 (pin 11 of the header)
pin=${1:-17}

echo "== Random numbers"
sysctl kern.random.random_sources
dd if=/dev/random of=/dev/null bs=1m count=100 2>&1 | tail -1

echo "== RP1 ADC"
sysctl dev.rp1_adc.0 | grep -v '%'

echo "== GPIO $pin"
dev=
for d in /dev/gpioc[0-9]*; do
    n=${d#/dev/gpioc}
    p=$(sysctl -n "dev.gpioc.$n.%parent" 2>/dev/null)
    echo "$d: $p, $(gpioctl -f "$d" -l 2>/dev/null | wc -l | tr -d ' ') pins"
    case $p in rp1_gpio*) dev=$d ;; esac
done
if [ -z "$dev" ]; then
    echo "FAIL: no RP1 GPIO"
else
    old=$(gpioctl -f "$dev" -l -v | grep "gpio$pin<")
    echo "before: $old"
    case $old in
    *'>'*) old=${old#*<}; old=${old%%>*} ;;
    esac
    case ,$old, in
    *,OUT,*) echo "SKIP: the pin is an output" ;;
    *)
        gpioctl -f "$dev" -c "$pin" IN PU; sleep 1
        up=$(gpioctl -f "$dev" "$pin")
        gpioctl -f "$dev" -c "$pin" IN PD; sleep 1
        down=$(gpioctl -f "$dev" "$pin")
        echo "pull-up reads $up, pull-down reads $down"
        if [ "$up" = 1 ] && [ "$down" = 0 ]; then
            echo "PASS"
        else
            echo "FAIL (or something is connected)"
        fi ;;
    esac
fi

echo "== LED"
ls /dev/led
if [ -c /dev/led/PWR ]; then
    echo "the LED of the board blinks for 10 seconds, look at it"
    echo f5 > /dev/led/PWR
    sleep 10
    echo 0 > /dev/led/PWR
fi
echo "done"
