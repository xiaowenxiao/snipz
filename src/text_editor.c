/* Text offsets are UTF-16 boundaries, just like WM_CHAR and GDI. */
#include "common.h"
#include <commdlg.h>
#include "ov_layout.inc"

extern uint8_t O[];
extern HFONT get_font(int key, bool bold);
extern RECT text_box(const WCHAR *, int, POINT, int, POINT *, int *);
extern void text_caret_update(void), text_caret_create(void), canvas_rebuild(void);
extern bool anno_copy(void *, const void *), op_push(int, int, void *);
extern int tool_px(int, int), prop_tool(void);

#define INT_AT(p, off) (*(int *)((p) + (off)))
#define VALUE(off) INT_AT(O, off)
#define BUF (*(WCHAR **)(O + OV_TE_BUF))
#define LEN VALUE(OV_TE_LEN)
#define CUR VALUE(OV_TE_CURSOR)

static int prev(const WCHAR *s, int i)
{
    if (!i) return 0;
    return i - 1 - (i >= 2 && IS_SURROGATE_PAIR(s[i-2], s[i-1]));
}

static int next(const WCHAR *s, int i, int n)
{
    if (i >= n) return n;
    return i + 1 + (i + 1 < n && IS_SURROGATE_PAIR(s[i], s[i+1]));
}

static void changed(void)
{
    VALUE(OV_ACT_VER)++;
    text_caret_update();
}

void text_insert(const WCHAR *src, int n)
{
    int room = TEXT_MAX - LEN;
    if (room <= 0 || n <= 0) return;
    int need = LEN + MINI(n, room) + 1;
    if (need > VALUE(OV_TE_CAP)) {
        int cap = MAXI(64, MAXI(need, VALUE(OV_TE_CAP) * 2));
        WCHAR *p = mem_grow(BUF, cap * sizeof(WCHAR));
        if (!p) return;
        BUF = p;
        VALUE(OV_TE_CAP) = cap;
    }
    /* Reserve the gap once even for long clipboard fragments. */
    int tail = LEN - CUR, gap = need - LEN - 1, count = 0;
    WCHAR *dst = BUF + CUR;
    memmove(dst + gap, dst, tail * sizeof(WCHAR));
    for (int i = 0; i < n && count < gap; i++) {
        WCHAR ch = src[i];
        if (ch == '\t') ch = ' ';
        if (ch < ' ' && ch != '\n') continue;
        if (count + 1 == room && IS_HIGH_SURROGATE(ch)) break;
        dst[count++] = ch;
    }
    memmove(dst + count, dst + gap, tail * sizeof(WCHAR));
    LEN += count;
    CUR += count;
    changed();
}

static int line_start(int i)
{
    while (i && BUF[i-1] != '\n') i--;
    return i;
}

static int line_end(int i)
{
    while (i < LEN && BUF[i] != '\n') i++;
    return i;
}

static int font_key(void) { return VALUE(OV_TE_PX) | VALUE(OV_TE_FONT); }

/* Fit by advance width, snapping to the closer edge of the glyph. */
static int nearest(int start, int x)
{
    int n = line_end(start) - start;
    if (!n || x <= 0) return start;
    HDC dc = *(HDC *)(O + OV_MDC);
    HGDIOBJ old = SelectObject(dc, get_font(font_key(), false));
    WCHAR *s = BUF + start;
    SIZE a = {0}, b = {0};
    int i = 0;
    if (GetTextExtentExPointW(dc, s, n, x, &i, NULL, &a) && i < n) {
        if (i && IS_SURROGATE_PAIR(s[i-1], s[i])) i--;
        int j = next(s, i, n);
        a.cx = 0;
        if (i) GetTextExtentPoint32W(dc, s, i, &a);
        if (GetTextExtentPoint32W(dc, s, j, &b) && x - a.cx >= b.cx - x) i = j;
    }
    SelectObject(dc, old);
    return start + i;
}

int text_click(POINT p)
{
    if (!O[OV_TE_ON]) return 0;
    int lh;
    POINT pos = *(POINT *)(O + OV_TE_POS);
    RECT r = text_box(BUF, LEN, pos, font_key(), NULL, &lh);
    int pad = (int)(4 * *(float *)(O + OV_S) + .5f);
    InflateRect(&r, pad, pad);
    if (lh <= 0 || !PtInRect(&r, p)) return 0;
    int row = (p.y - pos.y) / lh, start = 0;
    while (row-- > 0) {
        int end = line_end(start);
        if (end == LEN) break;
        start = end + 1;
    }
    CUR = nearest(start, p.x - pos.x);
    changed();
    return 1;
}

int text_navigation(int key)
{
    int i = CUR;
    switch (key) {
    case VK_LEFT: CUR = prev(BUF, i); break;
    case VK_RIGHT: CUR = next(BUF, i, LEN); break;
    case VK_HOME: CUR = line_start(i); break;
    case VK_END: CUR = line_end(i); break;
    case VK_UP: case VK_DOWN: {
        int start = line_start(i), end = line_end(i);
        if (key == VK_UP ? !start : end == LEN) break;
        POINT c;
        text_box(BUF, i, (POINT){0}, font_key(), &c, NULL);
        CUR = nearest(key == VK_UP ? line_start(start - 1) : end + 1, c.x);
        break;
    }
    case VK_BACK: case VK_DELETE: {
        int a = key == VK_BACK ? prev(BUF, i) : i;
        int b = key == VK_BACK ? i : next(BUF, i, LEN);
        if (a == b) return 1;
        memmove(BUF+a, BUF+b, (LEN-b) * sizeof(WCHAR));
        CUR = a;
        LEN -= b-a;
        break;
    }
    default: return 0;
    }
    changed();
    return 1;
}

/* Undo snapshots store immutable ids, never pointers into the growing table.
 * Keep the pixel size in the low word for the existing measurement/font caches. */
static LOGFONTW *fonts;
static unsigned font_count;

static int intern_font(LOGFONTW lf)
{
    lf.lfHeight = lf.lfWidth = lf.lfEscapement = lf.lfOrientation = 0;
    lf.lfQuality = ANTIALIASED_QUALITY;
    for (unsigned i = 0; i < font_count; i++)
        if (!memcmp(fonts+i, &lf, sizeof lf)) return (i+1) << 16;
    if (font_count >= 32767) return 0;
    LOGFONTW *p = mem_grow(fonts, (font_count+1) * sizeof lf);
    if (!p) return 0;
    fonts = p;
    fonts[font_count++] = lf;
    return font_count << 16;
}

HFONT create_text_font(unsigned key)
{
    unsigned id = key >> 16;
    if (!id || id > font_count) return NULL;
    LOGFONTW lf = fonts[id-1];
    lf.lfHeight = -(int)(key & 0xffff);
    return CreateFontIndirectW(&lf);
}

static uint8_t *picked_text(void)
{
    int i = VALUE(OV_PICK);
    if (i < 0 || i >= VALUE(OV_NANN)) return NULL;
    uint8_t *a = *(uint8_t **)(O + OV_ANN) + i * AN_BYTES;
    return INT_AT(a, AN_TOOL) == T_TEXT ? a : NULL;
}

static void apply_font(int id, int px)
{
    if (!id) return;
    uint8_t *a = picked_text();
    if (O[OV_TE_ON]) {
        VALUE(OV_TE_FONT) = id;
        VALUE(OV_TE_PX) = px;
        DestroyCaret();
        text_caret_create();
    } else if (a) {
        if (INT_AT(a, AN_FONT) == id && INT_AT(a, AN_SIZE) == px) return;
        uint64_t copy[AN_BYTES / 8];
        if (!anno_copy(copy, a) || !op_push(OP_EDIT, VALUE(OV_PICK), copy)) return;
        INT_AT(a, AN_FONT) = id;
        INT_AT(a, AN_SIZE) = px;
        canvas_rebuild();
    }
    VALUE(OV_DEFAULT_FONT) = id;
    VALUE(OV_DEFAULT_TEXT_PX) = px;
    VALUE(OV_ACT_VER)++;
}

void choose_text_font(void)
{
    if (prop_tool() != T_TEXT) return;
    uint8_t *a = picked_text();
    int px = VALUE(OV_DEFAULT_TEXT_PX);
    if (!px) px = tool_px(T_TEXT, VALUE(OV_SIZE_IDX));
    int key = O[OV_TE_ON] ? font_key() : a ? (INT_AT(a, AN_SIZE) | INT_AT(a, AN_FONT))
                                           : (px | VALUE(OV_DEFAULT_FONT));
    LOGFONTW lf = {0};
    if (!GetObjectW(get_font(key, false), sizeof lf, &lf)) return;
    CHOOSEFONTW cf = {sizeof cf};
    cf.hwndOwner = *(HWND *)(O + OV_HWND);
    cf.lpLogFont = &lf;
    cf.Flags = CF_SCREENFONTS | CF_INITTOLOGFONTSTRUCT | CF_NOVERTFONTS | CF_LIMITSIZE | CF_FORCEFONTEXIST;
    cf.nSizeMin = 6;
    cf.nSizeMax = 144;
    int pick = VALUE(OV_PICK), version = VALUE(OV_ACT_VER);
#ifdef QA_FONT_DIALOG
    extern BOOL qa_choose_font(CHOOSEFONTW *);
    BOOL ok = qa_choose_font(&cf);
#else
    typedef BOOL (WINAPI *Choose)(LPCHOOSEFONTW);
    HMODULE dll = LoadLibraryExW(L"comdlg32.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!dll) return;
    Choose choose = (Choose)(void *)GetProcAddress(dll, "ChooseFontW");
    BOOL ok = choose && choose(&cf);
    FreeLibrary(dll);
#endif
    if (!O[OV_ACTIVE] || VALUE(OV_PHASE) != PH_EDIT || pick != VALUE(OV_PICK)
        || version != VALUE(OV_ACT_VER)) return;
    if (ok && lf.lfHeight < 0) apply_font(intern_font(lf), -lf.lfHeight);
    else if (O[OV_TE_ON]) {
        DestroyCaret();
        text_caret_create();
    }
}
