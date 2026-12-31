// The IR bank as read-only data. vestigium_qspi.lds puts it at a fixed place in QSPI flash.
// ir_bank.bin is made from IRs/ by tools/build_ir_bank.py (see Makefile).
asm(".section .ir_bank,\"a\",%progbits\n"
    ".balign 32\n"
    ".global ir_bank\n"
    "ir_bank:\n"
    ".incbin \"ir_bank.bin\"\n"
    ".balign 4\n"
    ".text\n");
