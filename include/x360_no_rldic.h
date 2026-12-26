// Xenia, which emulators such as X360 Mobile are made from, skips rldic (xsdk:tools/xenia_scan.py). Here the assembler
// makes it of two instructions Xenia runs, with the same result, so a run there means something. The console runs both.
#ifndef X360_NO_RLDIC_H
#define X360_NO_RLDIC_H
__asm__(".macro rldic ra, rs, shift, first\n"
	"\trldicl \\ra, \\rs, \\shift, \\first\n"
	"\trldicr \\ra, \\ra, 0, 63 - (\\shift)\n"
	".endm\n");
#endif
