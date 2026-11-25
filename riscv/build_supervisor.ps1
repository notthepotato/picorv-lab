# Rebuild src/rv_supervisor_blob.h from riscv/supervisor.S (Windows PowerShell).
#
# Only needed if you change supervisor.S - the generated header is already in
# the repo, so the normal firmware build does NOT need a RISC-V toolchain.
# Needs LLVM (clang, ld.lld, llvm-objcopy, llvm-nm; e.g. "winget install LLVM.LLVM")
# and Python 3 on your PATH.
$ErrorActionPreference = "Stop"
Set-Location $PSScriptRoot
New-Item -ItemType Directory -Force -Path build | Out-Null
clang --target=riscv32-unknown-elf -march=rv32ima_zicsr_zifencei -mabi=ilp32 `
      -mno-relax -nostdlib -I../src -c supervisor.S -o build/supervisor.o
ld.lld -T supervisor.ld --no-relax -o build/supervisor.elf build/supervisor.o
llvm-objcopy -O binary build/supervisor.elf build/supervisor.bin
$trap = (llvm-nm build/supervisor.elf | Where-Object { $_ -match ' trap_entry$' }).Split(' ')[0]
python ../tools/bin2header.py build/supervisor.bin ../src/rv_supervisor_blob.h rv_supervisor_blob "0x$trap"
Write-Host "ok: trap_entry at 0x$trap"
