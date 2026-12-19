/* s2launcher: the player's program (Screamer2Restomod.exe). Three screens, big buttons, French or English from Windows.
 *   1 choose the CD image (.cue / .iso): a green tick when it is the Screamer 2 CD; S2_3DFX.EXE comes with the kit
 *     (files\S2_3DFX.EXE), otherwise a second button asks for it
 *   2 install: runs files\s2install.exe and shows its steps on a progress bar
 *   3 PLAY, plus Settings (the ini in Notepad), Uninstall, and the game pad state
 * Install folder: %LOCALAPPDATA%\Screamer2Restomod. If S2Restomod.exe is there, it opens on screen 3.
 * The kit: files\ next to this exe (or this exe's own folder): s2install.exe, s2rc.exe, bin\, clang-include\, include\, lib\. */
#define WIN32_LEAN_AND_MEAN
#define UNICODE
#define _UNICODE
#include <windows.h>
#include <commctrl.h>
#include <commdlg.h>
#include <shellapi.h>
#include <shlobj.h>
#include <stdio.h>
#include <wchar.h>

/* ---------------------------------------------------------------- text, French or English */
static int fr;
#define T(e, f) (fr ? L##f : L##e)

/* ---------------------------------------------------------------- state */
enum { ID_CD = 1, ID_EXE, ID_INSTALL, ID_PLAY, ID_SETTINGS, ID_UNINSTALL, ID_TIMER = 100 };
enum { WM_APP_LINE = WM_APP + 1, WM_APP_DONE };
static HWND hwnd, b_cd, b_exe, b_install, b_play, b_settings, b_uninstall, s_title, s_cdlabel, s_cd, s_exe, s_step, s_pad, progress;
static HFONT f_title, f_big, f_huge, f_text, f_small;
static HBRUSH br_bg;
static wchar_t kit[MAX_PATH], dest[MAX_PATH], cd_path[MAX_PATH], exe_path[MAX_PATH], err_text[512];
static int cd_ok = -1, exe_ok = -1, screen, cur_step, step_pc, installing;
static const COLORREF C_BG = RGB(18, 22, 34), C_TEXT = RGB(235, 238, 245), C_DIM = RGB(150, 158, 175), C_OK = RGB(90, 220, 110),
                      C_BAD = RGB(255, 95, 80), C_ORANGE = RGB(255, 120, 20), C_BLUE = RGB(52, 72, 110);

static int file_exists(const wchar_t *p) { DWORD a = GetFileAttributesW(p); return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY); }
static void join(wchar_t *out, const wchar_t *a, const wchar_t *b) { swprintf(out, MAX_PATH, L"%s\\%s", a, b); }

/* ---------------------------------------------------------------- running s2install */
/* runs s2install with the given arguments; with a window, each output line is posted (WM_APP_LINE), else the first line is
 * returned in out. Returns the exit code. */
typedef struct { wchar_t args[2048]; HWND post; } Job;
static DWORD run_install(const wchar_t *args, HWND post, char *out, int outn)
{
    SECURITY_ATTRIBUTES sa = { sizeof sa, NULL, TRUE }; HANDLE rd, wr;
    if (!CreatePipe(&rd, &wr, &sa, 0)) return 99;
    SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
    STARTUPINFOW si = { sizeof si }; si.dwFlags = STARTF_USESTDHANDLES; si.hStdOutput = wr; si.hStdError = wr;
    PROCESS_INFORMATION pi; wchar_t cmd[2400], exe[MAX_PATH]; join(exe, kit, L"s2install.exe");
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

/* a friendly sentence for s2install's last ERROR line */
static void friendly_error(const char *e, wchar_t *out, int n)
{
    if (strstr(e, "not Screamer 2")) swprintf(out, n, T("This CD image is not Screamer 2.", "Cette image de CD n'est pas Screamer 2."));
    else if (strstr(e, "not the expected S2_3DFX")) swprintf(out, n, T("This file is not the Screamer 2 3Dfx update (S2_3DFX.EXE).", "Ce fichier n'est pas la mise à jour 3Dfx de Screamer 2 (S2_3DFX.EXE)."));
    else if (strstr(e, "not a CD-ROM") || strstr(e, "cue sheet") || strstr(e, "too short") || strstr(e, "2352"))
        swprintf(out, n, T("This file is not a CD image the installer can read.", "Ce fichier n'est pas une image de CD que l'installeur sait lire."));
    else if (strstr(e, "disk full")) swprintf(out, n, T("The disk is full: free about 600 MB and try again.", "Le disque est plein : libère environ 600 Mo et recommence."));
    else swprintf(out, n, T("The installation failed.\n\nDetails: %S", "L'installation a échoué.\n\nDétails : %S"), e);
}

/* ---------------------------------------------------------------- screens */
static void show(HWND h, int on) { ShowWindow(h, on ? SW_SHOW : SW_HIDE); }
static void set_screen(int s)
{
    screen = s;
    show(s_cdlabel, s == 1); show(b_cd, s == 1); show(s_cd, s == 1);
    int need_exe = exe_ok != 1 || !exe_path[0];
    show(b_exe, s == 1 && need_exe); show(s_exe, s == 1 && need_exe); show(b_install, s == 1);
    show(s_step, s == 2); show(progress, s == 2);
    show(b_play, s == 3); show(b_settings, s == 3); show(b_uninstall, s == 3); show(s_pad, s == 3);
    EnableWindow(b_install, cd_ok == 1 && exe_ok == 1);
    InvalidateRect(hwnd, NULL, TRUE);
}
static void check_cd(void)
{
    wchar_t args[MAX_PATH + 32]; char out[512]; swprintf(args, MAX_PATH + 32, L"--check-cd \"%s\"", cd_path);
    SetCursor(LoadCursor(NULL, IDC_WAIT));
    DWORD code = run_install(args, NULL, out, sizeof out);
    int music = 0; cd_ok = code == 0 && sscanf(out, "OK %d", &music) == 1;
    wchar_t t[512];
    if (cd_ok) {
        if (music) swprintf(t, 512, T("\x2714  It is the Screamer 2 CD!  (%d music tracks)", "\x2714  C'est le bon CD !  (%d musiques)"), music);
        else swprintf(t, 512, T("\x2714  It is the Screamer 2 CD!  (no music in an .iso image)", "\x2714  C'est le bon CD !  (pas de musique avec une image .iso)"));
    } else { wchar_t f[400]; friendly_error(strncmp(out, "ERROR: ", 7) ? out : out + 7, f, 400); swprintf(t, 512, L"\x2716  %s", f); }
    SetWindowTextW(s_cd, t); set_screen(1);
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
    else if (!strncmp(l, "ERROR: ", 7)) friendly_error(l + 7, err_text, 512);
    else return;
    if (cur_step) SendMessageW(progress, PBM_SETPOS, step_lo[cur_step] + (step_hi[cur_step] - step_lo[cur_step]) * step_pc / 100, 0);
}
static int remove_install(void)
{
    wchar_t game[MAX_PATH]; join(game, dest, L"S2Restomod.exe");
    if (!file_exists(game)) return 0;   /* only a folder this program made */
    wchar_t from[MAX_PATH + 2] = { 0 }; wcscpy(from, dest);   /* double zero end for SHFileOperation */
    SHFILEOPSTRUCTW op = { hwnd, FO_DELETE, from, NULL, FOF_NOCONFIRMATION | FOF_SILENT | FOF_NOERRORUI };
    return SHFileOperationW(&op) == 0;
}

/* ---------------------------------------------------------------- game pad (XInput, optional) */
typedef DWORD (WINAPI *XGet)(DWORD, void *);
static XGet xget;
static void pad_update(void)
{
    if (!xget) { HMODULE m = LoadLibraryW(L"xinput1_4.dll"); if (!m) m = LoadLibraryW(L"xinput9_1_0.dll"); if (m) xget = (XGet)GetProcAddress(m, "XInputGetState"); }
    int on = 0; char st[16];
    if (xget) for (DWORD i = 0; i < 4; i++) if (xget(i, st) == 0) on = 1;
    SetWindowTextW(s_pad, on ? T("Game pad: connected", "Manette : branchée") : T("Game pad: not connected (the keyboard works)", "Manette : pas branchée (le clavier marche)"));
}

/* ---------------------------------------------------------------- drawing */
static void draw_button(DRAWITEMSTRUCT *d)
{
    int en = !(d->itemState & ODS_DISABLED), down = d->itemState & ODS_SELECTED, id = (int)d->CtlID;
    COLORREF fill = !en ? RGB(60, 64, 76) : (id == ID_PLAY || id == ID_INSTALL) ? C_ORANGE : C_BLUE;
    if (down) fill = RGB(GetRValue(fill) * 3 / 4, GetGValue(fill) * 3 / 4, GetBValue(fill) * 3 / 4);
    HBRUSH bb = CreateSolidBrush(C_BG); FillRect(d->hDC, &d->rcItem, bb); DeleteObject(bb);
    HBRUSH b = CreateSolidBrush(fill); HPEN pen = CreatePen(PS_SOLID, 1, fill);
    SelectObject(d->hDC, b); SelectObject(d->hDC, pen);
    int r = id == ID_PLAY ? 40 : 18;
    RoundRect(d->hDC, d->rcItem.left, d->rcItem.top, d->rcItem.right, d->rcItem.bottom, r, r);
    DeleteObject(b); DeleteObject(pen);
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
        f_title = font(52, 1); f_huge = font(72, 1); f_big = font(30, 1); f_text = font(24, 0); f_small = font(19, 0);
        s_title = mk(L"STATIC", L"SCREAMER 2  RESTOMOD", WS_VISIBLE | SS_CENTER, 0, 24, 860, 64, 0, f_title);
        s_cdlabel = mk(L"STATIC", T("Your Screamer 2 CD (an image: .cue or .iso)", "Ton CD de Screamer 2 (une image : .cue ou .iso)"), SS_CENTER, 40, 130, 780, 34, 0, f_text);
        b_cd = mk(L"BUTTON", T("Choose the CD image...", "Choisir l'image du CD..."), BS_OWNERDRAW, 230, 172, 400, 64, ID_CD, f_big);
        s_cd = mk(L"STATIC", L"", SS_CENTER, 40, 246, 780, 34, 0, f_text);
        b_exe = mk(L"BUTTON", T("Choose S2_3DFX.EXE...", "Choisir S2_3DFX.EXE..."), BS_OWNERDRAW, 230, 296, 400, 54, ID_EXE, f_text);
        s_exe = mk(L"STATIC", L"", SS_CENTER, 40, 356, 780, 30, 0, f_small);
        b_install = mk(L"BUTTON", T("INSTALL", "INSTALLER"), BS_OWNERDRAW, 280, 410, 300, 80, ID_INSTALL, f_big);
        s_step = mk(L"STATIC", L"", SS_CENTER, 40, 200, 780, 40, 0, f_big);
        progress = mk(PROGRESS_CLASSW, L"", 0, 110, 270, 640, 40, 0, f_text); SendMessageW(progress, PBM_SETRANGE, 0, MAKELPARAM(0, 100));
        b_play = mk(L"BUTTON", T("PLAY", "JOUER"), BS_OWNERDRAW, 230, 160, 400, 200, ID_PLAY, f_huge);
        s_pad = mk(L"STATIC", L"", SS_CENTER, 40, 380, 780, 30, 0, f_text);
        b_settings = mk(L"BUTTON", T("Settings", "Réglages"), BS_OWNERDRAW, 40, 460, 200, 50, ID_SETTINGS, f_text);
        b_uninstall = mk(L"BUTTON", T("Uninstall", "Désinstaller"), BS_OWNERDRAW, 620, 460, 200, 50, ID_UNINSTALL, f_text);
        wchar_t p[MAX_PATH]; join(p, kit, L"S2_3DFX.EXE");
        if (file_exists(p)) { wcscpy(exe_path, p); exe_ok = 1; }
        join(p, dest, L"S2Restomod.exe");
        SetTimer(h, ID_TIMER, 1000, NULL); pad_update();
        set_screen(file_exists(p) ? 3 : 1);
        /* tests: S2R_EXE / S2R_CD preselect the files, S2R_AUTO=1 presses INSTALL */
        { const wchar_t *e = _wgetenv(L"S2R_EXE"); if (e && screen == 1) { wcscpy(exe_path, e); check_exe(); } }
        { const wchar_t *e = _wgetenv(L"S2R_CD"); if (e && screen == 1) { wcscpy(cd_path, e); check_cd(); } }
        { const wchar_t *e = _wgetenv(L"S2R_AUTO"); if (e && screen == 1 && cd_ok == 1 && exe_ok == 1) start_install(); }
        return 0; }
    case WM_CTLCOLORSTATIC: {
        HDC dc = (HDC)w; HWND c = (HWND)l; SetBkColor(dc, C_BG);
        COLORREF col = C_TEXT;
        if (c == s_title) col = C_ORANGE;
        else if (c == s_cd) col = cd_ok == 1 ? C_OK : C_BAD;
        else if (c == s_exe) col = exe_ok == 1 ? C_OK : C_BAD;
        else if (c == s_pad || c == s_cdlabel) col = C_DIM;
        SetTextColor(dc, col); return (LRESULT)br_bg; }
    case WM_DRAWITEM: draw_button((DRAWITEMSTRUCT *)l); return TRUE;
    case WM_COMMAND:
        switch (LOWORD(w)) {
        case ID_CD: if (pick(cd_path, T("CD image (*.cue, *.iso)\0*.cue;*.iso\0", "Image de CD (*.cue, *.iso)\0*.cue;*.iso\0"), T("Your Screamer 2 CD image", "Ton image de CD Screamer 2"))) check_cd(); break;
        case ID_EXE: if (pick(exe_path, L"S2_3DFX.EXE\0S2_3DFX.EXE;*.exe\0", L"S2_3DFX.EXE")) check_exe(); break;
        case ID_INSTALL: if (cd_ok == 1 && exe_ok == 1) start_install(); break;
        case ID_PLAY: {
            wchar_t g[MAX_PATH]; join(g, dest, L"S2Restomod.exe");
            STARTUPINFOW si = { sizeof si }; PROCESS_INFORMATION pi;
            if (CreateProcessW(g, NULL, NULL, NULL, FALSE, 0, NULL, dest, &si, &pi)) { CloseHandle(pi.hProcess); CloseHandle(pi.hThread); ShowWindow(h, SW_MINIMIZE); }
            else MessageBoxW(h, T("The game could not start.", "Le jeu n'a pas pu démarrer."), L"Screamer 2 Restomod", MB_ICONERROR);
            break; }
        case ID_SETTINGS: { wchar_t ini[MAX_PATH]; join(ini, dest, L"S2Restomod.ini"); ShellExecuteW(h, L"open", L"notepad.exe", ini, NULL, SW_SHOWNORMAL); break; }
        case ID_UNINSTALL:
            if (MessageBoxW(h, T("Remove the installed game? (Your CD image is not touched.)", "Enlever le jeu installé ? (Ton image de CD n'est pas touchée.)"),
                            L"Screamer 2 Restomod", MB_YESNO | MB_ICONQUESTION) == IDYES) {
                if (remove_install()) { cd_ok = -1; SetWindowTextW(s_cd, L""); set_screen(1); }
                else MessageBoxW(h, T("Could not remove the game (is it still running?).", "Impossible d'enlever le jeu (il tourne encore ?)."), L"Screamer 2 Restomod", MB_ICONERROR);
            }
            break;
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
        if (w == 0) { SendMessageW(progress, PBM_SETPOS, 100, 0); set_screen(3); }
        else { MessageBoxW(h, err_text[0] ? err_text : T("The installation failed.", "L'installation a échoué."), L"Screamer 2 Restomod", MB_ICONERROR); set_screen(1); }
        return 0;
    case WM_CLOSE:
        if (installing && MessageBoxW(h, T("The installation is not finished. Quit anyway?", "L'installation n'est pas finie. Quitter quand même ?"), L"Screamer 2 Restomod", MB_YESNO | MB_ICONQUESTION) != IDYES) return 0;
        DestroyWindow(h); return 0;
    case WM_DESTROY: PostQuitMessage(0); return 0;
    }
    return DefWindowProcW(h, m, w, l);
}

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE prev, PWSTR cmdline, int show_)
{
    (void)prev; (void)cmdline;
    fr = PRIMARYLANGID(GetUserDefaultUILanguage()) == LANG_FRENCH;
    { const wchar_t *e = _wgetenv(L"S2R_LANG"); if (e) fr = e[0] == L'f'; }   /* test: S2R_LANG=fr / en */
    /* the kit: files\ next to this exe, else this exe's folder */
    wchar_t me[MAX_PATH], p[MAX_PATH]; GetModuleFileNameW(NULL, me, MAX_PATH); *wcsrchr(me, L'\\') = 0;
    join(kit, me, L"files"); join(p, kit, L"s2install.exe");
    if (!file_exists(p)) wcscpy(kit, me);
    /* install folder: %LOCALAPPDATA%\Screamer2Restomod (env S2R_DEST overrides, for tests) */
    { const wchar_t *e = _wgetenv(L"S2R_DEST"); wchar_t la[MAX_PATH];
      if (e) wcscpy(dest, e); else if (SHGetFolderPathW(NULL, CSIDL_LOCAL_APPDATA, NULL, 0, la) == S_OK) join(dest, la, L"Screamer2Restomod"); else wcscpy(dest, L"C:\\Screamer2Restomod"); }
    INITCOMMONCONTROLSEX ic = { sizeof ic, ICC_PROGRESS_CLASS }; InitCommonControlsEx(&ic);
    br_bg = CreateSolidBrush(C_BG);
    WNDCLASSW wc = { 0 }; wc.lpfnWndProc = wndproc; wc.hInstance = inst; wc.lpszClassName = L"S2Restomod"; wc.hbrBackground = br_bg;
    wc.hCursor = LoadCursor(NULL, IDC_ARROW); wc.hIcon = LoadIcon(NULL, IDI_APPLICATION);
    RegisterClassW(&wc);
    RECT r = { 0, 0, 860, 540 }; DWORD st = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX; AdjustWindowRect(&r, st, FALSE);
    HWND h = CreateWindowW(L"S2Restomod", L"Screamer 2 Restomod", st, CW_USEDEFAULT, CW_USEDEFAULT, r.right - r.left, r.bottom - r.top, NULL, NULL, inst, NULL);
    ShowWindow(h, show_); UpdateWindow(h);
    MSG msg; while (GetMessageW(&msg, NULL, 0, 0)) { TranslateMessage(&msg); DispatchMessageW(&msg); }
    return 0;
}
