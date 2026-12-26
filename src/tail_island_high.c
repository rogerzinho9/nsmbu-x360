// Room tools/tail_branches.py fills after the link; amid the game's code, for what is over 32 MB past the low one.
__asm__(".section .text\n\t.balign 16\n\t.globl tail_island_high\ntail_island_high:\n\t.space 32768\n\t.globl tail_island_high_end\ntail_island_high_end:\n");
