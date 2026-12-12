#!/bin/sh
# Подготовка рабочих копий дисков для теста 2753 (nano-модули algo/full_modules).
# Оригиналы не изменяются; ОС пишет в копии в этом каталоге.
set -eu
DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
cp /home/azizz/Yandex.Disk/re-dispak/nanodisp/build/algo_full_modules_disk/2753 "$DIR/2053"
cp /home/azizz/Yandex.Disk/simh/BESM6/MD/2048 "$DIR/2048"
cp /home/azizz/Yandex.Disk/simh/BESM6/MD/2095 "$DIR/2095"
cp /home/azizz/Yandex.Disk/simh/BESM6/MB/drum1x.bin "$DIR/drum1x.bin"
cp /home/azizz/Yandex.Disk/simh/BESM6/MB/drum2x.bin "$DIR/drum2x.bin"
cp /home/azizz/Yandex.Disk/simh/BESM6/boot_dispak.b6 "$DIR/boot_dispak.b6"
echo "ok: test 2753 disks prepared in $DIR"
