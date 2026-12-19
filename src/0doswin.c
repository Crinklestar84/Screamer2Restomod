/* The 32-bit Windows build's DOS window (conventional memory, guest 0x10000-0x110000 area): 1 MB in the image right after
 * the headers. It must start below 0x40000 (host_win32.c reserve_dos_memory). This file sorts FIRST in src\ (build.cmd
 * compiles and links src\*.c in name order) and uses the plain .text section, so the linker puts it before every function
 * (in host_win32.c, .text$zdos ended up after 320 KB of code once the port grew: "conventional memory unavailable"). */
#if defined(_WIN32) && !defined(_WIN64)
__asm__(".section .text,\"xr\"\n\t.balign 4096\n\t.globl _dos_window\n_dos_window:\n\t.zero 0x100000\n\t.text\n");
#endif
