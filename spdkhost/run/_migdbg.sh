#!/bin/bash
set -u
ROOT=~/lzd; KEY=$ROOT/lzd_key
SSH="ssh -i $KEY -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null -o ConnectTimeout=15"
pkill -f 'name lzd-' 2>/dev/null; sleep 2
MIGRATE=1 bash $ROOT/scripts/boot.sh migdbg 6 0 0 > /dev/null
P=$(cat $ROOT/runs/migdbg/port)
for i in $(seq 1 90); do $SSH -p $P ubuntu@127.0.0.1 true 2>/dev/null && break; sleep 2; done
timeout 120 scp -i $KEY -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null -P $P $ROOT/spdk/build/examples/lzdtest ubuntu@127.0.0.1:z > /dev/null 2>&1
$SSH -p $P ubuntu@127.0.0.1 'bash -s' << 'INNER' > /dev/null 2>&1
sudo cp ~/z /usr/local/bin/lzdtest
sudo modprobe uio_pci_generic 2>/dev/null
B=$(grep -l 0x5845 /sys/bus/pci/devices/*/device | head -1 | xargs dirname | xargs basename)
echo uio_pci_generic | sudo tee /sys/bus/pci/devices/$B/driver_override >/dev/null
[ -e /sys/bus/pci/drivers/nvme/$B ] && echo $B | sudo tee /sys/bus/pci/drivers/nvme/unbind >/dev/null
echo $B | sudo tee /sys/bus/pci/drivers/uio_pci_generic/bind >/dev/null
INNER
$SSH -p $P ubuntu@127.0.0.1 'sudo stdbuf -oL /usr/local/bin/lzdtest -m native -t t14' > $ROOT/runs/migdbg/out.txt 2>&1
grep -a 'FAIL\|LZDTEST' $ROOT/runs/migdbg/out.txt
sleep 1
grep -a 'LZMIG' $ROOT/runs/migdbg/qemu.log | head -3
kill $(cat $ROOT/runs/migdbg/qemu.pid) 2>/dev/null
