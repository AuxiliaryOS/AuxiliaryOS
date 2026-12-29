# SPDX-License-Identifier: GPL-3.0-or-later
# partitions.sh FOLDER: every operation on partitions of a disk image. FOLDER has part_test, tools/ with the lib*.so of the
# app, and head and tail: the first and last MiB of a 9 GiB disk with 4096 byte sectors, partition 1 of 64 MiB at 8 MiB
# and partition 2 of 5 GiB behind it.
# root, on Android. $1: folder of its own
D=$1; T=$D/part_test; F=$D/tools; cd $D || exit 1; rm -f disk.img; truncate -s 9G disk.img; dd if=head of=disk.img conv=notrunc 2>/dev/null; dd if=tail of=disk.img bs=1M seek=9215 conv=notrunc 2>/dev/null
chcon u:object_r:vold_data_file:s0 disk.img; L=$($T loop $D/disk.img) || exit 1; case $L in /dev/block/loop*) ;; *) exit 1;; esac; echo "disk $L"; n=${L##*/}
sleep 1
ls /dev/block/${n}p*; S=$(blockdev --getsz ${L}p2)
[ -b ${L}p2 ] || { ls /sys/block/$n; exit 1; }; dmctl create auxosapptest linear 0 $S ${L}p2 0; sleep 1; M=$(dmctl getpath auxosapptest); echo "mapping $M"
$F/libmkfs.f2fs.so -f -q $M; mkdir -p $D/data; mount -t f2fs $M $D/data || exit 1
e() { echo "$1"; shift; $T $F ${L}p2 $D/data "$@"; }
i=0; while [ $i -lt 28 ]; do dd if=/dev/urandom of=data/f$i bs=1M count=100 2>/dev/null; i=$((i+1)); done; sync
i=0; while [ $i -lt 24 ]; do rm data/f$i; i=$((i+2)); done; sync; (cd data && md5sum f* > ../sums); df -k data | tail -1
G=1073741824
e "grow userdata" "{\"action\":\"partition-resize\",\"device\":\"${L}p2\",\"size\":6442450944}"
e "rename userdata" "{\"action\":\"partition-edit\",\"device\":\"${L}p2\",\"name\":\"x\"}"
e "delete front" "{\"action\":\"partition-delete\",\"device\":\"${L}p1\"}"
e "userdata far too small" "{\"action\":\"partition-resize\",\"device\":\"${L}p2\",\"size\":2147483648}"
e "shrink userdata to 4.2G" "{\"action\":\"partition-resize\",\"device\":\"${L}p2\",\"size\":4508876800}"
blockdev --getsize64 ${L}p2; (cd data && md5sum -c ../sums | grep -vc OK); echo "writes after"; dd if=/dev/zero of=data/new bs=1M count=200 2>&1 | tail -1; sync
s=4584374272
for f in ext4 f2fs exfat fat32; do
 e "create $f" "{\"action\":\"partition-create\",\"disk\":\"$L\",\"start\":$s,\"size\":$G,\"name\":\"\\u540d\\u5b57 $f\",\"fs\":\"$f\",\"label\":\"VOL\"}"
 P=${L}p3; mkdir -p m; t=$f; [ $f = fat32 ] && t=vfat; mount -t $t $P m && dd if=/dev/urandom of=m/a bs=1M count=300 2>/dev/null; a=$(md5sum m/a | cut -c1-32); df -k m | tail -1
 e "delete while mounted" "{\"action\":\"partition-delete\",\"device\":\"$P\"}"; umount -D m
 e "grow" "{\"action\":\"partition-resize\",\"device\":\"$P\",\"size\":2147483648}"; mount -t $t $P m; df -k m | tail -1; [ "$(md5sum m/a | cut -c1-32)" = $a ] && echo same || echo DIFFERENT; umount -D m
 e "shrink" "{\"action\":\"partition-resize\",\"device\":\"$P\",\"size\":751828992}"; mount -t $t $P m; df -k m | tail -1; [ "$(md5sum m/a | cut -c1-32)" = $a ] && echo same || echo DIFFERENT; umount -D m
 e "shrink below" "{\"action\":\"partition-resize\",\"device\":\"$P\",\"size\":107374182}"
 e "rename" "{\"action\":\"partition-edit\",\"device\":\"$P\",\"name\":\"\\u65b0\\u540d\\u5b57\"}"
 e "type and flags" "{\"action\":\"partition-edit\",\"device\":\"$P\",\"type\":\"swap\",\"flags\":[\"hidden\",\"readonly\"]}"; e "unknown flag" "{\"action\":\"partition-edit\",\"device\":\"$P\",\"flags\":[\"x\"]}"
 e "back" "{\"action\":\"partition-edit\",\"device\":\"$P\",\"type\":\"linux\",\"flags\":[]}"; e "too large" "{\"action\":\"partition-resize\",\"device\":\"$P\",\"size\":9663676416}"
 e "format again" "{\"action\":\"partition-format\",\"device\":\"$P\",\"fs\":\"ext4\"}"; e "delete" "{\"action\":\"partition-delete\",\"device\":\"$P\"}"
done
f=ntfs; P=${L}p3; e "create ntfs" "{\"action\":\"partition-create\",\"disk\":\"$L\",\"start\":$s,\"size\":$G,\"name\":\"win\",\"fs\":\"ntfs\",\"label\":\"Windows\"}"
e "limits" "{\"action\":\"partition-limits\",\"device\":\"$P\"}"; e "grow" "{\"action\":\"partition-resize\",\"device\":\"$P\",\"size\":2147483648}"
e "shrink (needs chkdsk)" "{\"action\":\"partition-resize\",\"device\":\"$P\",\"size\":751828992}"; $F/libwintool.so volume info $P | tail -1; e "format ntfs again" "{\"action\":\"partition-format\",\"device\":\"$P\",\"fs\":\"ntfs\"}"
e "shrink" "{\"action\":\"partition-resize\",\"device\":\"$P\",\"size\":751828992}"; $F/libwintool.so volume info $P | tail -1
echo "== backup and restore"; e "format ext4" "{\"action\":\"partition-format\",\"device\":\"$P\",\"fs\":\"ext4\"}"; mount -t ext4 $P m; dd if=/dev/urandom of=m/a bs=1M count=200 2>/dev/null; umount -D m; a=$(md5sum $P | cut -c1-32)
c() { echo "$1"; $T copy "$2" $3; }
for z in true false; do
 c "backup compress=$z" "{\"action\":\"partition-backup\",\"device\":\"$P\",\"compress\":$z}" $D/b.$z; du -k b.$z
 dd if=/dev/urandom of=$P bs=1M count=300 2>/dev/null; sync; c "restore" "{\"action\":\"partition-restore\",\"device\":\"$P\"}" $D/b.$z; [ "$(md5sum $P | cut -c1-32)" = $a ] && echo same || echo DIFFERENT
done
[ "$(md5sum b.false | cut -c1-32)" = $a ] && echo "raw image same" || echo "raw image DIFFERENT"
printf X | dd of=b.true bs=1 seek=100000000 conv=notrunc 2>/dev/null; c "restore damaged" "{\"action\":\"partition-restore\",\"device\":\"$P\"}" $D/b.true
truncate -s 100000000 b.true; c "restore cut off" "{\"action\":\"partition-restore\",\"device\":\"$P\"}" $D/b.true; [ "$(md5sum $P | cut -c1-32)" = $a ] && echo "untouched" || echo "TOUCHED"
c "restore too large" "{\"action\":\"partition-restore\",\"device\":\"${L}p1\"}" $D/b.false; c "restore to userdata" "{\"action\":\"partition-restore\",\"device\":\"${L}p2\"}" $D/b.false
c "backup front" "{\"action\":\"partition-backup\",\"device\":\"${L}p1\",\"compress\":true}" $D/b.front; du -k b.front; rm -f b.*
ls /dev/block/${n}p*; cat /sys/class/block/${n}p*/size
umount -D data; dmctl delete auxosapptest; cp $F/libfsck.f2fs.so ./fsck.f2fs; ./fsck.f2fs ${L}p2 | grep -iE 'fail|fix|Done|ok\.\.' | tail -12
mount -t f2fs ${L}p2 data && (cd data && md5sum -c ../sums | grep -vc OK); umount -D data; sync; losetup -d $L; dd if=disk.img of=head2 bs=1M count=1 2>/dev/null; dd if=disk.img of=tail2 bs=1M skip=9215 2>/dev/null; rm -f disk.img; dmesg | grep -iE 'f2fs.*(error|warn|incons)|BUG|WARNING' | tail -5
