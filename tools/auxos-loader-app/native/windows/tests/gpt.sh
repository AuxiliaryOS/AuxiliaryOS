# SPDX-License-Identifier: GPL-3.0-or-later
set -e; cd "$(dirname "$0")"; export PATH=$PATH:/sbin:/usr/sbin
g++ -std=c++20 -Wall -Wextra -O1 -fsanitize=address,undefined -o t -I../host gpt_test.cpp ../host/gpt.cpp
for s in 512 4096; do rm -f d.img; truncate -s 2G d.img
printf 'label: gpt\nstart=%s,size=%s,name=one\nstart=%s,size=%s,name=two\nstart=%s,size=%s,name=three\n' $((8<<20)) $((64<<20)) $((72<<20)) $((512<<20)) $((800<<20)) $((900<<20)) | awk -v s=$s -F'[=,]' '/start/{printf "start=%d,size=%d,name=%s\n",$2/s,$4/s,$6;next}{print}' | sfdisk -q --sector-size $s d.img
echo "sector $s"; ./t d.img $s; sfdisk --sector-size $s --verify d.img; sfdisk --sector-size $s -d d.img | tail -4; done; rm -f d.img t
