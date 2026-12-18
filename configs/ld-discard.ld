/* Added to the default link script of every final program link (sdk.conf, SDK_LDFLAGS_FINAL; INSERT keeps the rest).
   .MIPS.abiflags / .reginfo: the FP ABI note and its PT_MIPS_ABIFLAGS header.  The kernel reads it only to choose the
   FP mode (arch_check_elf, under CONFIG_MIPS_O32_FP64_SUPPORT, which is not set: no FPU); without the header the
   program is accepted as it is. */
SECTIONS { /DISCARD/ : { *(.MIPS.abiflags) *(.reginfo) } }
INSERT AFTER .text;
