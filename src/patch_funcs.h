/* Whole-function replacements applied at the entry of game functions (LE addresses). Shared by
 * src/patches.c (applied to the loaded image) and tools/s2rc.c (applied to the image it translates,
 * so the generated C is the patched code; `int Fx` there becomes a direct host call, rc_hostint). */
typedef struct { uint32_t va; uint8_t orig[8]; int olen; uint8_t repl[8]; int rlen; const char *what; } FuncPatch;
static const FuncPatch func_patches[] = {
    /* DOS/4GW DLL API used to bind Glide: init check / LoadModule / GetProcAddress */
    { 0xe95c0, { 0x56, 0x66, 0x83, 0x3d }, 4, { 0xb8, 0x01, 0, 0, 0, 0xc3 }, 6, "DLL subsystem present" },
    { 0xe997c, { 0x55, 0x57, 0x56, 0x53, 0x06 }, 5, { 0xcd, 0xf2, 0xc3 }, 3, "LoadModule -> runtime" },
    { 0xe9b84, { 0 }, 0, { 0xcd, 0xf3, 0xc3 }, 3, "GetProcAddress -> runtime" },
    /* HMI SOS: detection succeeds without HMIDET.386, driver init is emulated (sound.c) */
    { 0xdba19, { 0 }, 0, { 0x31, 0xc0, 0xc3 }, 3, "sosDETInitSystem -> ok" },
    { 0xdbbee, { 0 }, 0, { 0x31, 0xc0, 0xc3 }, 3, "sosDETFindDevice -> ok" },
    { 0xdc42d, { 0 }, 0, { 0x31, 0xc0, 0xc3 }, 3, "sosDETGetCaps -> ok" },
    { 0xdbb66, { 0 }, 0, { 0x31, 0xc0, 0xc3 }, 3, "sosDETUnInit -> ok" },
    { 0xd8d25, { 0 }, 0, { 0xcd, 0xf5, 0xc3 }, 3, "sosDIGIInitDriver -> runtime" },
    { 0xd91d3, { 0 }, 0, { 0x31, 0xc0, 0xc3 }, 3, "sosDIGIUnInitDriver -> ok" },
    /* view distance: the far-plane routine is replaced by the host (set_far_plane, int FC) */
    { 0x849d4, { 0x60, 0xa3 }, 2, { 0xcd, 0xfc, 0xc3 }, 3, "far plane -> runtime" },
    /* full track (env S2FULLTRACK): the per-cell visibility list (PVS) count read by 7bd14 comes from
     * the host (pvs_count, int FD), which returns 0 to make the object search walk every grid cell */
    { 0x7bd49, { 0x8b, 0x42, 0x24 }, 3, { 0xcd, 0xfd, 0x90 }, 3, "PVS count -> runtime" },
    /* new renderer NR3: per drawn object (84028, right after 83e9c stored the object at [0x7d4e4 + D8h]),
     * the host learns which object the next Glide triangles belong to (nr_obj_draw, int FE, does sub eax,eax) */
    { 0x84033, { 0x2b, 0xc0 }, 2, { 0xcd, 0xfe }, 2, "object draw -> runtime (NR3)" },
    /* look around (right stick): at the entry of 83d68 (eax = camera object, builds the view), pushad + push ds become
     * int FF; the host does both, then turns the camera object (nrcam.c cam_view; restored at the buffer swap) */
    { 0x83d68, { 0x60, 0x1e }, 2, { 0xcd, 0xff }, 2, "camera view -> runtime (look around)" },
};
