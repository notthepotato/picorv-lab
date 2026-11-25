#!/bin/sh
# Rebuild src/rv_supervisor_blob.h from riscv/supervisor.S.
#
# You only need this if you change supervisor.S - the generated header is
# already in the repo, so the normal firmware build does NOT need a RISC-V
# toolchain. Needs clang + ld.lld + llvm-objcopy + llvm-nm (any LLVM >= 15)
# and python3.
set -e
cd "$(dirname "$0")"
OUT=build
mkdir -p $OUT
clang --target=riscv32-unknown-elf -march=rv32ima_zicsr_zifencei -mabi=ilp32 \
      -mno-relax -nostdlib -I../src -c supervisor.S -o $OUT/supervisor.o
ld.lld -T supervisor.ld --no-relax -o $OUT/supervisor.elf $OUT/supervisor.o
llvm-objcopy -O binary $OUT/supervisor.elf $OUT/supervisor.bin
TRAP=$(llvm-nm $OUT/supervisor.elf | awk '$3=="trap_entry"{print $1}')
python3 ../tools/bin2header.py $OUT/supervisor.bin ../src/rv_supervisor_blob.h \
        rv_supervisor_blob 0x$TRAP
echo "ok: $(wc -c < $OUT/supervisor.bin) bytes, trap_entry at 0x$TRAP"
