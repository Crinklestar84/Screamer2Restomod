/* s2launcher: the player's program (Screamer2Restomod.exe). Big buttons, French or English from Windows.
 *   screen 1: the CD (an image .cue / .iso, or a Screamer 2 CD found in a drive): green tick once s2install --check-cd
 *             found every game file; S2_3DFX.EXE from the kit (files\S2_3DFX.EXE), else a second button asks for it;
 *             the install folder (Change...); disk space checked; INSTALL
 *   screen 2: install: runs s2install and shows its steps on a progress bar
 *   screen 3: PLAY, Settings (the ini in Notepad), game pad state
 *   Uninstall: on screens 1 and 3 (when a game is installed), and in Windows Settings > Apps (an entry made at install;
 *   its uninstaller is the copy of this program in the install folder, run with --uninstall)
 * Install folder: <chosen folder>\Screamer2Restomod, default %LOCALAPPDATA%\Screamer2Restomod, remembered in
 * HKCU\Software\Screamer2Restomod (InstallDir). Uninstall only removes a folder named Screamer2Restomod with the game in it.
 * The kit: files\ next to this exe (or this exe's own folder): s2install.exe, s2rc.exe, bin\, clang-include\, include\, lib\. */
#define WIN32_LEAN_AND_MEAN
#define UNICODE
#define _UNICODE
#include <windows.h>
#include <commctrl.h>
#include <commdlg.h>
#include <shellapi.h>
#include <shlobj.h>
#include <dbt.h>
#include <stdio.h>
#include <wchar.h>

/* ---------------------------------------------------------------- text, French or English */
static int fr, noask;   /* noask: env S2R_NOASK (tests) skips the confirmation and information boxes */
#define T(e, f) (fr ? L##f : L##e)
#define APP L"Screamer 2 Restomod"
#define VERSION L"0.0.1"
#define REG_APP L"Software\\Screamer2Restomod"
#define REG_UNINST L"Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\Screamer2Restomod"
#define DIRNAME L"Screamer2Restomod"

/* ---------------------------------------------------------------- state */
enum { ID_CD = 1, ID_DRIVE, ID_EXE, ID_FOLDER, ID_INSTALL, ID_PLAY, ID_SETTINGS, ID_UNINSTALL, ID_TIMER = 100 };
enum { WM_APP_LINE = WM_APP + 1, WM_APP_DONE };
static HWND hwnd, b_cd, b_drive, b_exe, b_folder, b_install, b_play, b_settings, b_uninstall;
static HWND s_title, s_cdlabel, s_cd, s_exe, s_folder, s_step, s_pad, progress;
static HFONT f_title, f_big, f_huge, f_text, f_small;
static HBRUSH br_bg;
static wchar_t me_path[MAX_PATH], me_dir[MAX_PATH], kit[MAX_PATH], dest[MAX_PATH], cd_path[MAX_PATH], exe_path[MAX_PATH], err_text[512];
static wchar_t drive_letter;   /* a drive with the Screamer 2 CD in it, or 0 */
static int cd_ok = -1, exe_ok = -1, space_ok = 1, screen, cur_step, step_pc, installing, need_mb;
static const COLORREF C_BG = RGB(18, 22, 34), C_TEXT = RGB(235, 238, 245), C_DIM = RGB(150, 158, 175), C_OK = RGB(90, 220, 110),
                      C_BAD = RGB(255, 95, 80), C_ORANGE = RGB(255, 120, 20), C_BLUE = RGB(52, 72, 110);

static int file_exists(const wchar_t *p) { DWORD a = GetFileAttributesW(p); return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY); }
static int dir_exists(const wchar_t *p) { DWORD a = GetFileAttributesW(p); return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY); }
static void join(wchar_t *out, const wchar_t *a, const wchar_t *b) { swprintf(out, MAX_PATH, L"%s\\%s", a, b); }
static int installed_in(const wchar_t *d) { wchar_t g[MAX_PATH]; join(g, d, L"S2Restomod.exe"); return file_exists(g); }
static int installed(void) { return installed_in(dest); }

/* ---------------------------------------------------------------- registry */
static void reg_set_str(HKEY k, const wchar_t *name, const wchar_t *v) { RegSetValueExW(k, name, 0, REG_SZ, (const BYTE *)v, (DWORD)((wcslen(v) + 1) * 2)); }
static void reg_set_dword(HKEY k, const wchar_t *name, DWORD v) { RegSetValueExW(k, name, 0, REG_DWORD, (const BYTE *)&v, 4); }
static int reg_get_install_dir(wchar_t *out)
{
    DWORD n = MAX_PATH * 2, type; HKEY k;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, REG_APP, 0, KEY_READ, &k)) return 0;
    LONG r = RegQueryValueExW(k, L"InstallDir", NULL, &type, (BYTE *)out, &n); RegCloseKey(k);
    return r == 0 && type == REG_SZ;
}
static long long dir_size(const wchar_t *d)
{
    wchar_t pat[MAX_PATH]; join(pat, d, L"*"); WIN32_FIND_DATAW f; HANDLE h = FindFirstFileW(pat, &f); long long t = 0;
    if (h == INVALID_HANDLE_VALUE) return 0;
    do { if (!wcscmp(f.cFileName, L".") || !wcscmp(f.cFileName, L"..")) continue;
         if (f.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) { wchar_t s[MAX_PATH]; join(s, d, f.cFileName); t += dir_size(s); }
         else t += ((long long)f.nFileSizeHigh << 32) | f.nFileSizeLow; } while (FindNextFileW(h, &f));
    FindClose(h); return t;
}
/* after an install: this program copied into the install folder (it is the uninstaller), the folder remembered, and the
 * entry in Windows Settings > Apps */
static void register_install(void)
{
    wchar_t copy[MAX_PATH], cmd[MAX_PATH + 32], icon[MAX_PATH]; join(copy, dest, L"Screamer2Restomod.exe");
    if (_wcsicmp(copy, me_path)) CopyFileW(me_path, copy, FALSE);
    if (_wgetenv(L"S2R_DEST")) return;   /* test installs (env S2R_DEST) leave the registry alone */
    HKEY k;
    if (!RegCreateKeyExW(HKEY_CURRENT_USER, REG_APP, 0, NULL, 0, KEY_WRITE, NULL, &k, NULL)) { reg_set_str(k, L"InstallDir", dest); RegCloseKey(k); }
    if (!RegCreateKeyExW(HKEY_CURRENT_USER, REG_UNINST, 0, NULL, 0, KEY_WRITE, NULL, &k, NULL)) {
        swprintf(cmd, MAX_PATH + 32, L"\"%s\" --uninstall", copy); join(icon, dest, L"S2Restomod.exe");
        reg_set_str(k, L"DisplayName", APP); reg_set_str(k, L"DisplayVersion", VERSION); reg_set_str(k, L"Publisher", L"Screamer 2 Restomod contributors");
        reg_set_str(k, L"UninstallString", cmd); reg_set_str(k, L"DisplayIcon", icon); reg_set_str(k, L"InstallLocation", dest);
        reg_set_dword(k, L"EstimatedSize", (DWORD)(dir_size(dest) >> 10)); reg_set_dword(k, L"NoModify", 1); reg_set_dword(k, L"NoRepair", 1);
        RegCloseKey(k);
    }
}
static void unregister_install(void) { RegDeleteKeyW(HKEY_CURRENT_USER, REG_UNINST); RegDeleteKeyW(HKEY_CURRENT_USER, REG_APP); }

/* removes the install folder: only a folder named Screamer2Restomod holding the game (or a started install of it) */
static int safe_to_remove(const wchar_t *d)
{
    size_t n = wcslen(d), m = wcslen(DIRNAME);
    if (n < m + 4 || _wcsicmp(d + n - m, DIRNAME) || (d[n - m - 1] != L'\\')) return 0;
    wchar_t p[MAX_PATH]; join(p, d, L"S2");
    return installed_in(d) || dir_exists(p);
}
static int remove_dir(const wchar_t *d)
{
    if (!safe_to_remove(d)) return 0;
    wchar_t from[MAX_PATH + 2] = { 0 }; wcscpy(from, d);   /* double zero end for SHFileOperation */
    SHFILEOPSTRUCTW op = { NULL, FO_DELETE, from, NULL, FOF_NOCONFIRMATION | FOF_SILENT | FOF_NOERRORUI };
    return SHFileOperationW(&op) == 0 && !dir_exists(d);
}
/* the whole uninstall. If this program runs from inside the folder, a copy in %TEMP% does it (a running exe cannot be
 * deleted): returns 2 = handed over, quit now */
static int uninstall(HWND owner, int ask)
{
    if (ask && !noask && MessageBoxW(owner, T("Remove Screamer 2 Restomod from this computer?\n(Your CD and CD image are not touched.)",
                                    "Enlever Screamer 2 Restomod de cet ordinateur ?\n(Ton CD et ton image de CD ne sont pas touchés.)"), APP, MB_YESNO | MB_ICONQUESTION) != IDYES) return 0;
    size_t n = wcslen(dest);
    if (!_wcsnicmp(me_path, dest, n) && me_path[n] == L'\\') {
        wchar_t tmp[MAX_PATH], t2[MAX_PATH], cmd[2 * MAX_PATH + 64]; GetTempPathW(MAX_PATH, tmp); join(t2, tmp, L"s2r_uninstall.exe");
        if (!CopyFileW(me_path, t2, FALSE)) return 0;
        swprintf(cmd, 2 * MAX_PATH + 64, L"\"%s\" --uninstall-now \"%s\"", t2, dest);
        STARTUPINFOW si = { sizeof si }; PROCESS_INFORMATION pi;
        if (!CreateProcessW(t2, cmd, NULL, NULL, FALSE, 0, NULL, tmp, &si, &pi)) return 0;
        CloseHandle(pi.hProcess); CloseHandle(pi.hThread); return 2;
    }
    if (!remove_dir(dest)) { MessageBoxW(owner, T("Could not remove the game (is it still running?).", "Impossible d'enlever le jeu (il tourne encore ?)."), APP, MB_ICONERROR); return 0; }
    unregister_install();
    return 1;
}

/* ---------------------------------------------------------------- running s2install */
typedef struct { wchar_t args[2048]; HWND post; } Job;
static DWORD run_install(const wchar_t *args, HWND post, char *out, int outn)
{
    SECURITY_ATTRIBUTES sa = { sizeof sa, NULL, TRUE }; HANDLE rd, wr;
    if (!CreatePipe(&rd, &wr, &sa, 0)) return 99;
    SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
    STARTUPINFOW si = { sizeof si }; si.dwFlags = STARTF_USESTDHANDLES; si.hStdOutput = wr; si.hStdError = wr;
    PROCESS_INFORMATION pi; wchar_t cmd[2400], exe[MAX_PATH]; join(exe, kit, L"s2install.exe");
    if (!file_exists(exe)) { CloseHandle(rd); CloseHandle(wr); if (out && outn) snprintf(out, outn, "ERROR: the installer files are missing (files\\s2install.exe)"); return 97; }
    swprintf(cmd, 2400, L"\"%s\" %s", exe, args);
    if (!CreateProcessW(exe, cmd, NULL, NULL, TRUE, CREATE_NO_WINDOW, NULL, kit, &si, &pi)) { CloseHandle(rd); CloseHandle(wr); return 98; }
    CloseHandle(wr);
    char buf[4096], line[1024]; int ll = 0; DWORD n; if (out && outn) out[0] = 0;
    while (ReadFile(rd, buf, sizeof buf, &n, NULL) && n)
        for (DWORD i = 0; i < n; i++) {
            if (buf[i] == '\r') continue;
            if (buf[i] != '\n' && ll < (int)sizeof line - 1) { line[ll++] = buf[i]; continue; }
            line[ll] = 0; ll = 0;
            if (post) { char *copy = _strdup(line); PostMessageW(post, WM_APP_LINE, 0, (LPARAM)copy); }
            else if (out && !out[0]) snprintf(out, outn, "%s", line);
        }
    WaitForSingleObject(pi.hProcess, INFINITE); DWORD code = 1; GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hProcess); CloseHandle(pi.hThread); CloseHandle(rd);
    return code;
}
static DWORD WINAPI install_thread(LPVOID p)
{
    Job *j = p; DWORD code = run_install(j->args, j->post, NULL, 0);
    PostMessageW(j->post, WM_APP_DONE, code, 0); free(j); return 0;
}
/* a friendly sentence for s2install's ERROR line */
static void friendly_error(const char *e, wchar_t *out, int n)
{
    if (!strncmp(e, "ERROR: ", 7)) e += 7;
    if (strstr(e, "not Screamer 2")) swprintf(out, n, T("This CD is not Screamer 2.", "Ce CD n'est pas Screamer 2."));
    else if (strstr(e, "not the expected S2_3DFX")) swprintf(out, n, T("This file is not the Screamer 2 3Dfx update (S2_3DFX.EXE).", "Ce fichier n'est pas la mise à jour 3Dfx de Screamer 2 (S2_3DFX.EXE)."));
    else if (strstr(e, "incomplete") || strstr(e, "damaged")) swprintf(out, n, T("This CD image is incomplete or damaged.", "Cette image de CD est incomplète ou abîmée."));
    else if (strstr(e, "CD drive") || strstr(e, "table of contents")) swprintf(out, n, T("The CD in the drive could not be read.", "Le CD dans le lecteur n'a pas pu être lu."));
    else if (strstr(e, "not a CD-ROM") || strstr(e, "cue sheet") || strstr(e, "too short") || strstr(e, "2352"))
        swprintf(out, n, T("This file is not a CD image the installer can read.", "Ce fichier n'est pas une image de CD que l'installeur sait lire."));
    else if (strstr(e, "disk space") || strstr(e, "disk full")) swprintf(out, n, T("Not enough space on the disk.\n\n%S", "Pas assez de place sur le disque.\n\n%S"), e);
    else if (strstr(e, "installer files are missing")) swprintf(out, n, T("The installer files are missing: keep the files folder next to this program.", "Il manque les fichiers de l'installeur : garde le dossier files à côté de ce programme."));
    else swprintf(out, n, T("The installation failed.\n\nDetails: %S", "L'installation a échoué.\n\nDétails : %S"), e);
}

/* ---------------------------------------------------------------- CD in a drive */
static void scan_drives(void)
{
    wchar_t list[256]; drive_letter = 0;
    DWORD n = GetLogicalDriveStringsW(255, list);
    for (wchar_t *d = list; n && *d; d += wcslen(d) + 1) {
        if (GetDriveTypeW(d) != DRIVE_CDROM) continue;
        wchar_t label[64] = L""; UINT old = SetErrorMode(SEM_FAILCRITICALERRORS);
        BOOL ok = GetVolumeInformationW(d, label, 64, NULL, NULL, NULL, NULL, 0); SetErrorMode(old);
        if (ok && !_wcsicmp(label, L"SCREAM2")) { drive_letter = d[0]; break; }
    }
}

/* ---------------------------------------------------------------- screens */
static void show(HWND h, int on) { ShowWindow(h, on ? SW_SHOW : SW_HIDE); }
static void update_folder_text(void)
{
    wchar_t t[MAX_PATH + 64]; swprintf(t, MAX_PATH + 64, T("Install in:  %s", "Installer dans :  %s"), dest); SetWindowTextW(s_folder, t);
}
static void check_space(void)
{
    space_ok = 1; if (cd_ok != 1 || !need_mb) return;
    wchar_t root[4] = { dest[0], L':', L'\\', 0 }; ULARGE_INTEGER fb;
    if (GetDiskFreeSpaceExW(root, &fb, NULL, NULL) && (long long)(fb.QuadPart >> 20) < need_mb) {
        space_ok = 0; wchar_t t[256];
        swprintf(t, 256, T("\x2716  Not enough space on %c: (%d MB needed, %lld MB free)", "\x2716  Pas assez de place sur %c: (%d Mo nécessaires, %lld Mo libres)"), dest[0], need_mb, (long long)(fb.QuadPart >> 20));
        SetWindowTextW(s_cd, t);
    }
}
static void set_screen(int s)
{
    screen = s;
    int need_exe = exe_ok != 1 || !exe_path[0];
    show(s_cdlabel, s == 1); show(b_cd, s == 1); show(b_drive, s == 1 && drive_letter); show(s_cd, s == 1);
    show(b_exe, s == 1 && need_exe); show(s_exe, s == 1 && need_exe); show(s_folder, s == 1); show(b_folder, s == 1); show(b_install, s == 1);
    show(s_step, s == 2); show(progress, s == 2);
    show(b_play, s == 3); show(b_settings, s == 3); show(s_pad, s == 3);
    show(b_uninstall, (s == 1 || s == 3) && installed());
    /* the CD buttons: one in the middle, or the image button and the drive button side by side */
    if (drive_letter) { MoveWindow(b_cd, 70, 156, 350, 60, TRUE); MoveWindow(b_drive, 440, 156, 350, 60, TRUE); }
    else MoveWindow(b_cd, 230, 156, 400, 60, TRUE);
    if (drive_letter) { wchar_t t[96]; swprintf(t, 96, T("Use the CD in drive %c:", "Prendre le CD du lecteur %c:"), drive_letter); SetWindowTextW(b_drive, t); }
    if (s == 3) { MoveWindow(b_uninstall, 620, 466, 200, 50, TRUE); SendMessageW(b_uninstall, WM_SETFONT, (WPARAM)f_text, TRUE); }
    else { MoveWindow(b_uninstall, 660, 490, 170, 36, TRUE); SendMessageW(b_uninstall, WM_SETFONT, (WPARAM)f_small, TRUE); }
    EnableWindow(b_install, cd_ok == 1 && exe_ok == 1 && space_ok);
    InvalidateRect(hwnd, NULL, TRUE);
}
static void check_cd(void)
{
    wchar_t args[MAX_PATH + 32]; char out[512]; swprintf(args, MAX_PATH + 32, L"--check-cd \"%s\"", cd_path);
    HCURSOR old = SetCursor(LoadCursor(NULL, IDC_WAIT));
    DWORD code = run_install(args, NULL, out, sizeof out); SetCursor(old);
    int music = 0; need_mb = 0; cd_ok = code == 0 && sscanf(out, "OK %d %d", &music, &need_mb) >= 1;
    wchar_t t[512];
    if (cd_ok) {
        if (music) swprintf(t, 512, T("\x2714  It is the Screamer 2 CD!  (%d music tracks)", "\x2714  C'est le bon CD !  (%d musiques)"), music);
        else swprintf(t, 512, T("\x2714  It is the Screamer 2 CD!  (no music with an .iso image)", "\x2714  C'est le bon CD !  (pas de musique avec une image .iso)"));
    } else { wchar_t f[400]; friendly_error(out, f, 400); swprintf(t, 512, L"\x2716  %s", f); }
    SetWindowTextW(s_cd, t); check_space(); set_screen(1);
}
static void check_exe(void)
{
    wchar_t args[MAX_PATH + 32]; char out[512]; swprintf(args, MAX_PATH + 32, L"--check-exe \"%s\"", exe_path);
    DWORD code = run_install(args, NULL, out, sizeof out); exe_ok = code == 0;
    SetWindowTextW(s_exe, exe_ok ? T("\x2714  Screamer 2 3Dfx update found", "\x2714  Mise à jour 3Dfx de Screamer 2 trouvée")
                                 : T("\x2716  This is not S2_3DFX.EXE (the Screamer 2 3Dfx update)", "\x2716  Ce n'est pas S2_3DFX.EXE (la mise à jour 3Dfx de Screamer 2)"));
    set_screen(1);
}
static int pick(wchar_t *out, const wchar_t *filter, const wchar_t *title)
{
    OPENFILENAMEW o = { sizeof o }; wchar_t f[MAX_PATH] = L""; o.hwndOwner = hwnd; o.lpstrFilter = filter; o.lpstrFile = f; o.nMaxFile = MAX_PATH;
    o.lpstrTitle = title; o.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_HIDEREADONLY;
    if (!GetOpenFileNameW(&o)) return 0; wcscpy(out, f); return 1;
}
static void pick_folder(void)
{
    BROWSEINFOW bi = { 0 }; bi.hwndOwner = hwnd; bi.lpszTitle = T("Where to install Screamer 2 Restomod? (a Screamer2Restomod folder is made in it)", "Où installer Screamer 2 Restomod ? (un dossier Screamer2Restomod y sera créé)");
    bi.ulFlags = BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE;
    PIDLIST_ABSOLUTE id = SHBrowseForFolderW(&bi); if (!id) return;
    wchar_t p[MAX_PATH]; if (SHGetPathFromIDListW(id, p)) {
        size_t n = wcslen(p); while (n && p[n - 1] == L'\\') p[--n] = 0;
        size_t m = wcslen(DIRNAME);
        if (n >= m && !_wcsicmp(p + n - m, DIRNAME)) wcscpy(dest, p); else join(dest, p, DIRNAME);
        update_folder_text(); if (cd_ok == 1) { SetWindowTextW(s_cd, L""); check_cd(); } else set_screen(1);
    }
    CoTaskMemFree((void *)id);
}
static void start_install(void)
{
    Job *j = calloc(1, sizeof *j); j->post = hwnd;
    swprintf(j->args, 2048, L"\"%s\" \"%s\" \"%s\" \"%s\"", cd_path, dest, exe_path, kit);
    installing = 1; cur_step = 0; step_pc = 0; err_text[0] = 0;
    SendMessageW(progress, PBM_SETPOS, 0, 0); SetWindowTextW(s_step, T("Starting...", "On démarre..."));
    set_screen(2); SetTimer(hwnd, ID_TIMER + 1, 500, NULL);
    CloseHandle(CreateThread(NULL, 0, install_thread, j, 0, NULL));
}
/* overall progress: share of each of the 7 steps (step 7 = compiling, the long one) */
static const int step_lo[8] = { 0, 0, 2, 14, 15, 16, 30, 34 }, step_hi[8] = { 0, 2, 14, 15, 16, 30, 34, 100 };
static void on_line(const char *l)
{
    static const wchar_t *fr_steps[8] = { L"", L"Je vérifie le CD...", L"Je copie les fichiers du jeu...", L"J'écris les réglages...",
        L"Je copie la mise à jour 3Dfx...", L"Je copie les musiques du CD...", L"Je traduis le jeu...", L"Je construis le jeu (environ une minute)..." };
    static const wchar_t *en_steps[8] = { L"", L"Checking the CD...", L"Copying the game files...", L"Writing the settings...",
        L"Copying the 3Dfx update...", L"Copying the CD music...", L"Translating the game...", L"Building the game (about a minute)..." };
    int s, p;
    if (sscanf(l, "STEP %d/7", &s) == 1 && s >= 1 && s <= 7) { cur_step = s; step_pc = 0; SetWindowTextW(s_step, fr ? fr_steps[s] : en_steps[s]); }
    else if (sscanf(l, "PROGRESS %d", &p) == 1) step_pc = p;
    else if (!strncmp(l, "ERROR: ", 7)) friendly_error(l, err_text, 512);
    else return;
    if (cur_step) SendMessageW(progress, PBM_SETPOS, step_lo[cur_step] + (step_hi[cur_step] - step_lo[cur_step]) * step_pc / 100, 0);
}

/* ---------------------------------------------------------------- game pad (XInput, optional) */
typedef DWORD (WINAPI *XGet)(DWORD, void *);
static XGet xget;
static void pad_update(void)
{
    if (!xget) { HMODULE m = LoadLibraryW(L"xinput1_4.dll"); if (!m) m = LoadLibraryW(L"xinput9_1_0.dll"); if (m) xget = (XGet)(void *)GetProcAddress(m, "XInputGetState"); }
    int on = 0; char st[16];
    if (xget) for (DWORD i = 0; i < 4; i++) if (xget(i, st) == 0) on = 1;
    SetWindowTextW(s_pad, on ? T("Game pad: connected", "Manette : branchée") : T("Game pad: not connected (the keyboard works)", "Manette : pas branchée (le clavier marche)"));
}

/* ---------------------------------------------------------------- drawing */
static void draw_button(DRAWITEMSTRUCT *d)
{
    int en = !(d->itemState & ODS_DISABLED), down = d->itemState & ODS_SELECTED, id = (int)d->CtlID;
    COLORREF fill = !en ? RGB(60, 64, 76) : (id == ID_PLAY || id == ID_INSTALL) ? C_ORANGE : id == ID_UNINSTALL ? RGB(90, 50, 60) : C_BLUE;
    if (down) fill = RGB(GetRValue(fill) * 3 / 4, GetGValue(fill) * 3 / 4, GetBValue(fill) * 3 / 4);
    HBRUSH bb = CreateSolidBrush(C_BG); FillRect(d->hDC, &d->rcItem, bb); DeleteObject(bb);
    HBRUSH b = CreateSolidBrush(fill); HPEN pen = CreatePen(PS_SOLID, 1, fill);
    HGDIOBJ ob = SelectObject(d->hDC, b), op = SelectObject(d->hDC, pen);
    int r = id == ID_PLAY ? 40 : 18;
    RoundRect(d->hDC, d->rcItem.left, d->rcItem.top, d->rcItem.right, d->rcItem.bottom, r, r);
    SelectObject(d->hDC, ob); SelectObject(d->hDC, op); DeleteObject(b); DeleteObject(pen);
    wchar_t t[128]; GetWindowTextW(d->hwndItem, t, 128);
    SetBkMode(d->hDC, TRANSPARENT); SetTextColor(d->hDC, en ? RGB(255, 255, 255) : RGB(130, 134, 146));
    SelectObject(d->hDC, (HFONT)SendMessageW(d->hwndItem, WM_GETFONT, 0, 0));
    DrawTextW(d->hDC, t, -1, &d->rcItem, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
}
static HWND mk(const wchar_t *cls, const wchar_t *text, DWORD style, int x, int y, int w, int h, int id, HFONT f)
{
    HWND c = CreateWindowExW(0, cls, text, WS_CHILD | style, x, y, w, h, hwnd, (HMENU)(INT_PTR)id, GetModuleHandleW(NULL), NULL);
    SendMessageW(c, WM_SETFONT, (WPARAM)f, TRUE); return c;
}
static HFONT font(int h, int bold) { return CreateFontW(h, 0, 0, 0, bold ? FW_BOLD : FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI"); }

static LRESULT CALLBACK wndproc(HWND h, UINT m, WPARAM w, LPARAM l)
{
    switch (m) {
    case WM_CREATE: {
        hwnd = h;
        f_title = font(52, 1); f_huge = font(72, 1); f_big = font(28, 1); f_text = font(22, 0); f_small = font(18, 0);
        s_title = mk(L"STATIC", L"SCREAMER 2  RESTOMOD", WS_VISIBLE | SS_CENTER, 0, 24, 860, 64, 0, f_title);
        s_cdlabel = mk(L"STATIC", T("Your Screamer 2 CD (in a drive, or an image: .cue or .iso)", "Ton CD de Screamer 2 (dans le lecteur, ou une image : .cue ou .iso)"), SS_CENTER, 40, 116, 780, 32, 0, f_text);
        b_cd = mk(L"BUTTON", T("Choose a CD image...", "Choisir une image de CD..."), BS_OWNERDRAW, 230, 156, 400, 60, ID_CD, f_big);
        b_drive = mk(L"BUTTON", L"", BS_OWNERDRAW, 440, 156, 350, 60, ID_DRIVE, f_big);
        s_cd = mk(L"STATIC", L"", SS_CENTER, 30, 224, 800, 30, 0, f_text);
        b_exe = mk(L"BUTTON", T("Choose S2_3DFX.EXE...", "Choisir S2_3DFX.EXE..."), BS_OWNERDRAW, 280, 262, 300, 44, ID_EXE, f_text);
        s_exe = mk(L"STATIC", L"", SS_CENTER, 30, 310, 800, 26, 0, f_small);
        s_folder = mk(L"STATIC", L"", SS_LEFT | SS_PATHELLIPSIS, 40, 352, 600, 28, 0, f_small);
        b_folder = mk(L"BUTTON", T("Change...", "Changer..."), BS_OWNERDRAW, 660, 346, 160, 36, ID_FOLDER, f_small);
        b_install = mk(L"BUTTON", T("INSTALL", "INSTALLER"), BS_OWNERDRAW, 280, 404, 300, 74, ID_INSTALL, f_big);
        s_step = mk(L"STATIC", L"", SS_CENTER, 40, 200, 780, 40, 0, f_big);
        progress = mk(PROGRESS_CLASSW, L"", 0, 110, 270, 640, 40, 0, f_text); SendMessageW(progress, PBM_SETRANGE, 0, MAKELPARAM(0, 100));
        b_play = mk(L"BUTTON", T("PLAY", "JOUER"), BS_OWNERDRAW, 230, 150, 400, 200, ID_PLAY, f_huge);
        s_pad = mk(L"STATIC", L"", SS_CENTER, 40, 372, 780, 30, 0, f_text);
        b_settings = mk(L"BUTTON", T("Settings", "Réglages"), BS_OWNERDRAW, 40, 466, 200, 50, ID_SETTINGS, f_text);
        b_uninstall = mk(L"BUTTON", T("Uninstall", "Désinstaller"), BS_OWNERDRAW, 660, 490, 170, 36, ID_UNINSTALL, f_small);
        wchar_t p[MAX_PATH]; join(p, kit, L"S2_3DFX.EXE");
        if (file_exists(p)) { wcscpy(exe_path, p); exe_ok = 1; }
        scan_drives(); update_folder_text();
        SetTimer(h, ID_TIMER, 1000, NULL); pad_update();
        set_screen(installed() ? 3 : 1);
        /* an install made before the Windows entry existed: add it */
        { HKEY k; if (installed() && !_wgetenv(L"S2R_DEST") && RegOpenKeyExW(HKEY_CURRENT_USER, REG_UNINST, 0, KEY_READ, &k)) register_install(); else if (installed() && !_wgetenv(L"S2R_DEST")) RegCloseKey(k); }
        /* tests: S2R_EXE / S2R_CD preselect the files, S2R_AUTO=1 presses INSTALL */
        { const wchar_t *e = _wgetenv(L"S2R_EXE"); if (e && screen == 1) { wcscpy(exe_path, e); check_exe(); } }
        { const wchar_t *e = _wgetenv(L"S2R_CD"); if (e && screen == 1) { wcscpy(cd_path, e); check_cd(); } }
        { const wchar_t *e = _wgetenv(L"S2R_AUTO"); if (e && screen == 1 && cd_ok == 1 && exe_ok == 1 && space_ok) start_install(); }
        return 0; }
    case WM_CTLCOLORSTATIC: {
        HDC dc = (HDC)w; HWND c = (HWND)l; SetBkColor(dc, C_BG);
        COLORREF col = C_TEXT;
        if (c == s_title) col = C_ORANGE;
        else if (c == s_cd) col = cd_ok == 1 && space_ok ? C_OK : C_BAD;
        else if (c == s_exe) col = exe_ok == 1 ? C_OK : C_BAD;
        else if (c == s_pad || c == s_cdlabel || c == s_folder) col = C_DIM;
        SetTextColor(dc, col); return (LRESULT)br_bg; }
    case WM_DRAWITEM: draw_button((DRAWITEMSTRUCT *)l); return TRUE;
    case WM_DEVICECHANGE:   /* a CD put in or taken out */
        if (screen == 1 && (w == DBT_DEVICEARRIVAL || w == DBT_DEVICEREMOVECOMPLETE)) { scan_drives(); set_screen(1); }
        return TRUE;
    case WM_COMMAND:
        switch (LOWORD(w)) {
        case ID_CD: if (pick(cd_path, T("CD image (*.cue, *.iso)\0*.cue;*.iso\0", "Image de CD (*.cue, *.iso)\0*.cue;*.iso\0"), T("Your Screamer 2 CD image", "Ton image de CD Screamer 2"))) check_cd(); break;
        case ID_DRIVE: if (drive_letter) { swprintf(cd_path, MAX_PATH, L"%c:", drive_letter); check_cd(); } break;
        case ID_EXE: if (pick(exe_path, L"S2_3DFX.EXE\0S2_3DFX.EXE;*.exe\0", L"S2_3DFX.EXE")) check_exe(); break;
        case ID_FOLDER: pick_folder(); break;
        case ID_INSTALL: if (cd_ok == 1 && exe_ok == 1 && space_ok) start_install(); break;
        case ID_PLAY: {
            wchar_t g[MAX_PATH]; join(g, dest, L"S2Restomod.exe");
            STARTUPINFOW si = { sizeof si }; PROCESS_INFORMATION pi;
            if (CreateProcessW(g, NULL, NULL, NULL, FALSE, 0, NULL, dest, &si, &pi)) { CloseHandle(pi.hProcess); CloseHandle(pi.hThread); ShowWindow(h, SW_MINIMIZE); }
            else MessageBoxW(h, T("The game could not start.", "Le jeu n'a pas pu démarrer."), APP, MB_ICONERROR);
            break; }
        case ID_SETTINGS: { wchar_t ini[MAX_PATH]; join(ini, dest, L"S2Restomod.ini"); ShellExecuteW(h, L"open", L"notepad.exe", ini, NULL, SW_SHOWNORMAL); break; }
        case ID_UNINSTALL: {
            int r = uninstall(h, 1);
            if (r == 2) { DestroyWindow(h); break; }
            if (r == 1) { MessageBoxW(h, T("Screamer 2 Restomod was removed.", "Screamer 2 Restomod a été enlevé."), APP, MB_ICONINFORMATION);
                          cd_ok = -1; SetWindowTextW(s_cd, L""); set_screen(1); }
            break; }
        }
        return 0;
    case WM_TIMER:
        if (w == ID_TIMER && screen == 3) pad_update();
        if (w == ID_TIMER + 1 && installing && cur_step == 7 && step_pc < 95) {   /* the compiler prints nothing: move slowly (about 60 s) */
            step_pc++; SendMessageW(progress, PBM_SETPOS, step_lo[7] + (step_hi[7] - step_lo[7]) * step_pc / 100, 0); }
        return 0;
    case WM_APP_LINE: { char *s = (char *)l; on_line(s); free(s); return 0; }
    case WM_APP_DONE:
        installing = 0; KillTimer(h, ID_TIMER + 1);
        if (w == 0) { SendMessageW(progress, PBM_SETPOS, 100, 0); register_install(); set_screen(3); }
        else { MessageBoxW(h, err_text[0] ? err_text : T("The installation failed.", "L'installation a échoué."), APP, MB_ICONERROR); set_screen(1); }
        return 0;
    case WM_CLOSE:
        if (installing && MessageBoxW(h, T("The installation is not finished. Quit anyway?", "L'installation n'est pas finie. Quitter quand même ?"), APP, MB_YESNO | MB_ICONQUESTION) != IDYES) return 0;
        DestroyWindow(h); return 0;
    case WM_DESTROY: PostQuitMessage(0); return 0;
    }
    return DefWindowProcW(h, m, w, l);
}

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE prev, PWSTR cmdline, int show_)
{
    (void)prev;
    fr = PRIMARYLANGID(GetUserDefaultUILanguage()) == LANG_FRENCH;
    { const wchar_t *e = _wgetenv(L"S2R_LANG"); if (e) fr = e[0] == L'f'; }   /* test: S2R_LANG=fr / en */
    noask = _wgetenv(L"S2R_NOASK") != NULL;
    GetModuleFileNameW(NULL, me_path, MAX_PATH); wcscpy(me_dir, me_path); *wcsrchr(me_dir, L'\\') = 0;

    /* --uninstall-now <folder>: the copy in %TEMP% removes the folder, then itself */
    int argc; wchar_t **argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (argc >= 3 && !wcscmp(argv[1], L"--uninstall-now")) {
        wcscpy(dest, argv[2]); int ok = 0;
        for (int i = 0; i < 20 && !(ok = remove_dir(dest)); i++) Sleep(250);   /* the program in the folder is quitting */
        if (ok) unregister_install();
        if (!noask) MessageBoxW(NULL, ok ? T("Screamer 2 Restomod was removed.", "Screamer 2 Restomod a été enlevé.")
                             : T("Could not remove the game (is it still running?).", "Impossible d'enlever le jeu (il tourne encore ?)."), APP, ok ? MB_ICONINFORMATION : MB_ICONERROR);
        wchar_t cmd[MAX_PATH + 64]; swprintf(cmd, MAX_PATH + 64, L"cmd.exe /c ping -n 3 127.0.0.1 >nul & del \"%s\"", me_path);
        STARTUPINFOW si = { sizeof si }; PROCESS_INFORMATION pi;
        if (CreateProcessW(NULL, cmd, NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, NULL, &si, &pi)) { CloseHandle(pi.hProcess); CloseHandle(pi.hThread); }
        return ok ? 0 : 1;
    }

    /* the kit: files\ next to this exe, else this exe's folder */
    wchar_t p[MAX_PATH]; join(kit, me_dir, L"files"); join(p, kit, L"s2install.exe");
    if (!file_exists(p)) wcscpy(kit, me_dir);
    /* the install folder: this program's own folder when it is the copy in an install, else the remembered one, else
     * %LOCALAPPDATA%\Screamer2Restomod (env S2R_DEST overrides, for tests) */
    { const wchar_t *e = _wgetenv(L"S2R_DEST"); wchar_t la[MAX_PATH];
      if (e) wcscpy(dest, e);
      else if (installed_in(me_dir)) wcscpy(dest, me_dir);
      else if (!reg_get_install_dir(dest) || !installed_in(dest)) {
          if (SHGetFolderPathW(NULL, CSIDL_LOCAL_APPDATA, NULL, 0, la) == S_OK) join(dest, la, DIRNAME); else wcscpy(dest, L"C:\\" DIRNAME); } }

    /* --uninstall (from Windows Settings > Apps) */
    if (argc >= 2 && !wcscmp(argv[1], L"--uninstall")) {
        int r = uninstall(NULL, 1);
        if (r == 1 && !noask) MessageBoxW(NULL, T("Screamer 2 Restomod was removed.", "Screamer 2 Restomod a été enlevé."), APP, MB_ICONINFORMATION);
        return r ? 0 : 1;
    }
    LocalFree(argv); (void)cmdline;

    CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);   /* the folder dialog */
    INITCOMMONCONTROLSEX ic = { sizeof ic, ICC_PROGRESS_CLASS }; InitCommonControlsEx(&ic);
    br_bg = CreateSolidBrush(C_BG);
    WNDCLASSW wc = { 0 }; wc.lpfnWndProc = wndproc; wc.hInstance = inst; wc.lpszClassName = L"S2Restomod"; wc.hbrBackground = br_bg;
    wc.hCursor = LoadCursor(NULL, IDC_ARROW); wc.hIcon = LoadIcon(NULL, IDI_APPLICATION);
    RegisterClassW(&wc);
    RECT r = { 0, 0, 860, 540 }; DWORD st = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX; AdjustWindowRect(&r, st, FALSE);
    HWND h = CreateWindowW(L"S2Restomod", APP L"  " VERSION, st, CW_USEDEFAULT, CW_USEDEFAULT, r.right - r.left, r.bottom - r.top, NULL, NULL, inst, NULL);
    ShowWindow(h, show_); UpdateWindow(h);
    MSG msg; while (GetMessageW(&msg, NULL, 0, 0)) { TranslateMessage(&msg); DispatchMessageW(&msg); }
    return 0;
}
