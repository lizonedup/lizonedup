#!/bin/bash
set -u
ROOT=~/lzd; KEY=$ROOT/lzd_key
SSH="ssh -i $KEY -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null -o ConnectTimeout=15"
pkill -f 'name lzd-' 2>/dev/null; sleep 2
bash $ROOT/scripts/boot.sh t13 6 0 0 > /dev/null
P=$(cat $ROOT/runs/t13/port)
for i in $(seq 1 90); do $SSH -p $P ubuntu@127.0.0.1 true 2>/dev/null && break; sleep 2; done
timeout 120 scp -i $KEY -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null -P $P $ROOT/spdk/build/examples/lzdtest ubuntu@127.0.0.1:lzdtest-new > /dev/null 2>&1
$SSH -p $P ubuntu@127.0.0.1 'bash -s' << 'INNER' > /dev/null 2>&1
sudo cp ~/lzdtest-new /usr/local/bin/lzdtest
sudo modprobe uio_pci_generic 2>/dev/null
BDF=$(grep -l 0x5845 /sys/bus/pci/devices/*/device | head -1 | xargs dirname | xargs basename)
echo uio_pci_generic | sudo tee /sys/bus/pci/devices/$BDF/driver_override > /dev/null
[ -e /sys/bus/pci/drivers/nvme/$BDF ] && echo $BDF | sudo tee /sys/bus/pci/drivers/nvme/unbind > /dev/null
echo $BDF | sudo tee /sys/bus/pci/drivers/uio_pci_generic/bind > /dev/null
INNER
$SSH -p $P ubuntu@127.0.0.1 'sudo stdbuf -oL /usr/local/bin/lzdtest -m native -t t1,t5,t13' > $ROOT/runs/t13/out.txt 2>&1
grep -a 'PASS\|FAIL\|T13' $ROOT/runs/t13/out.txt
kill $(cat $ROOT/runs/t13/qemu.pid) 2>/dev/null
