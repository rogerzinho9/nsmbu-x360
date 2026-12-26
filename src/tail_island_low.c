// Room tools/tail_branches.py fills after the link; in the section xsdk's linker script puts first.
__asm__(".section .text.xsdk_thunk_tail_island,\"ax\",@progbits\n\t.balign 16\n\t.globl tail_island_low\ntail_island_low:\n\t.space 32768\n\t.globl tail_island_low_end\ntail_island_low_end:\n");
