#!/bin/bash
set -u
ROOT=~/lzd; KEY=$ROOT/lzd_key
SSH="ssh -i $KEY -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null -o ConnectTimeout=15"
run() {
  local NAME=$1 ENVV=$2 TESTS=$3
  pkill -f 'name lzd-' 2>/dev/null; sleep 2
  env $ENVV bash $ROOT/scripts/boot.sh $NAME 6 0 0 > /dev/null
  local P=$(cat $ROOT/runs/$NAME/port)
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
  $SSH -p $P ubuntu@127.0.0.1 "sudo stdbuf -oL /usr/local/bin/lzdtest -m native -t $TESTS" > $ROOT/runs/$NAME/out.txt 2>&1
  echo "[$NAME] $(grep -a 'LZDTEST' $ROOT/runs/$NAME/out.txt | tail -1)"
  grep -a 'FAIL' $ROOT/runs/$NAME/out.txt | head -3
  kill $(cat $ROOT/runs/$NAME/qemu.pid) 2>/dev/null; sleep 2
}
run mode-default 'X=1' 'info,t1,t2,t3,t4,t5,t9,t11,t13'
run mode-migrate 'MIGRATE=1' 't14'
