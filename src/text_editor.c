/* UTF-16 editor. The live editor uses a bounded scratch array. Committed
 * annotations and history store only runs after the NUL-terminated string,
 * so the annotation still owns just one allocation. */
#include "draw.h"
#include "image.h"
#include "lang.h"
#include "ov_layout.inc"
#include <commdlg.h>

extern uint8_t O[];
extern int kColors[];
extern HFONT get_font(int key, bool bold);
extern void text_caret_create(void), canvas_rebuild(void), text_paste(void);
extern bool anno_copy(void *, const void *), op_push(int, int, void *);
extern int tool_px(int, int), prop_tool(void);
#define AT(p, off) (*(int *)((p) + (off)))
#define V(off) AT(O,off)
#define BUF (*(WCHAR **)(O + OV_TE_BUF))
#define LEN V(OV_TE_LEN)
#define CUR V(OV_TE_CURSOR)
#define POS (*(POINT *)(O + OV_TE_POS))
#define OWNER (*(HWND *)(O + OV_HWND))
#define MDC (*(HDC *)(O + OV_MDC))
#define ACTIVE O[OV_TE_ON]

typedef struct { int key, color; } Style;
typedef struct { int end; Style style; int base; } Run;
typedef struct { int count; Run runs[]; } Formats;

static Style *live;
static int live_cap;
static WCHAR pending_high;

int rich_reserve(int n)
{
    if (n<=live_cap) return 1;
    int capacity=MAXI(64,MAXI(n,live_cap*2));
    Style *p=mem_grow(live,capacity*sizeof(Style));
    if (!p) return 0;
    live=p;
    live_cap=capacity;
    return 1;
}

void rich_release(void)
{
    mem_free(live);
    live=NULL;
    live_cap=0;
}
static int anchor;
int rich_selected(void) { return ACTIVE && anchor!=CUR; }
static int lo(void) { return MINI(anchor,CUR); }
static int hi(void) { return MAXI(anchor,CUR); }
static bool same(Style a, Style b) { return a.key == b.key && a.color == b.color; }
static Style typing(void) { return (Style){V(OV_TE_PX) | V(OV_TE_FONT), V(OV_TE_COLOR)}; }
static void set_typing(Style s)
{
    V(OV_TE_FONT) = s.key & ~65535;
    V(OV_TE_PX) = s.key & 65535;
    V(OV_TE_COLOR) = s.color;
}

static int offset(int n) { return (n+2)*2 & ~3; }
static Formats *formats(const WCHAR *p, int n) { return (Formats *)((uint8_t *)p + offset(n)); }
static size_t bytes(int n, int count) { return offset(n)+sizeof(Formats)+count*sizeof(Run); }

WCHAR *rich_copy(const WCHAR *p, int n)
{
    size_t size = bytes(n,formats(p,n)->count);
    WCHAR *out = mem_alloc(size);
    if (out) memcpy(out,p,size);
    return out;
}

int rich_equal(const WCHAR *a, const WCHAR *b, int n)
{
    int count = formats(a,n)->count;
    return count == formats(b,n)->count && !memcmp(a,b,bytes(n,count));
}

WCHAR *rich_save(void)
{
    int count = 0;
    for (int i=0;i<LEN;i++) if (!i || !same(live[i],live[i-1])) count++;
    WCHAR *p = mem_alloc(bytes(LEN,count));
    if (!p) return NULL;
    if (LEN) memcpy(p,BUF,LEN*2);
    Formats *f = formats(p,LEN);
    for (int i=0;i<LEN;i++)
        if (i+1==LEN || !same(live[i],live[i+1]))
            f->runs[f->count++] = (Run){i+1,live[i],live[i].key&65535};
    return p;
}

static void unpack(const WCHAR *p)
{
    Formats *f = formats(p,LEN);
    int i=0;
    for (int j=0;j<f->count;j++)
        while (i<f->runs[j].end) live[i++] = f->runs[j].style;
}

int rich_unchanged(const WCHAR *p,int n)
{
    if (n!=LEN || memcmp(p,BUF,n*2)) return 0;
    Formats *f = formats(p,n);
    int i=0;
    for (int j=0;j<f->count;j++)
        while (i<f->runs[j].end) if (!same(live[i++],f->runs[j].style)) return 0;
    return 1;
}

typedef struct { WCHAR *p; int n, cursor, anchor; Style style; } Snapshot;
typedef struct { Snapshot states[48]; int count; } Stack;
static Stack past, future;
static void clear(Stack *stack)
{
    while (stack->count) mem_free(stack->states[--stack->count].p);
}

void rich_clear(void)
{
    clear(&past);
    clear(&future);
    anchor=0;
    pending_high=0;
}

void rich_begin(const WCHAR *p)
{
    rich_clear();
    anchor=p ? CUR : 0;
    if (p && LEN) {
        unpack(p);
        set_typing(live[LEN-1]);
    }
}

void rich_finish(void)
{
    if (LEN) set_typing(live[0]);
    rich_clear();
}

int rich_history(void) { return (!!past.count) | ((!!future.count)<<1); }

static bool push(Stack *stack)
{
    WCHAR *p = rich_save();
    if (!p) return false;
    if (stack->count == COUNTOF(stack->states)) {
        mem_free(stack->states[0].p);
        memmove(stack->states,stack->states+1,--stack->count*sizeof(Snapshot));
    }
    stack->states[stack->count++] = (Snapshot){p,LEN,CUR,anchor,typing()};
    return true;
}

static void record(void)
{
    if (!push(&past)) clear(&past);
    clear(&future);
}

static void changed(void)
{
    V(OV_ACT_VER)++;
    DestroyCaret();
    text_caret_create();
    if (rich_selected()) HideCaret(OWNER);
}

static void history(Stack *from,Stack *to)
{
    if (!from->count || !push(to)) return;
    Snapshot snap=from->states[--from->count];
    LEN=snap.n;
    CUR=snap.cursor;
    anchor=snap.anchor;
    if (LEN) memcpy(BUF,snap.p,LEN*2); /* capacity never shrinks within an edit */
    unpack(snap.p);
    set_typing(snap.style);
    mem_free(snap.p);
    changed();
}

static int prev(int i)
{
    if (!i) return 0;
    return i-1-(i>=2 && IS_SURROGATE_PAIR(BUF[i-2],BUF[i-1]));
}

static int next(int i)
{
    if (i>=LEN) return LEN;
    return i+1+(i+1<LEN && IS_SURROGATE_PAIR(BUF[i],BUF[i+1]));
}

static void move_to(int i,bool extend)
{
    CUR=i;
    if (!extend) anchor=i;
    if (LEN) set_typing(live[anchor!=CUR ? lo() : i ? i-1 : 0]);
    changed();
}

static void replace(int a,int b,const WCHAR *src,int n)
{
    int tail=LEN-b, need=a+tail+n+1;
    if (!rich_reserve(need)) return;
    if (need>V(OV_TE_CAP)) {
        int cap=MAXI(64,MAXI(need,V(OV_TE_CAP)*2));
        WCHAR *p=mem_grow(BUF,cap*2);
        if (!p) return;
        BUF=p;
        V(OV_TE_CAP)=cap;
    }
    record();
    memmove(BUF+a+n,BUF+b,tail*2);
    memmove(live+a+n,live+b,tail*sizeof(Style));
    if (n) memcpy(BUF+a,src,n*2);
    for (int i=a;i<a+n;i++) live[i]=typing();
    LEN=need-1;
    move_to(a+n,false);
}

void text_insert(const WCHAR *src,int n)
{
    /* WM_CHAR delivers supplementary characters as two messages. Never
     * create a selection or undo boundary in the middle of the pair. */
    WCHAR pair[2]={pending_high,0};
    pending_high=0;
    if (n==1 && IS_HIGH_SURROGATE(src[0])) { pending_high=src[0]; return; }
    if (n==1 && IS_LOW_SURROGATE(src[0])) {
        if (!pair[0]) return;
        pair[1]=src[0];
        src=pair;
        n=2;
    }
    int room=TEXT_MAX-LEN+hi()-lo(), count=0;
    if (room<=0 || n<=0) return;
    WCHAR short_text[16];
    WCHAR *clean=MINI(room,n)<=16 ? short_text : mem_alloc(MINI(room,n)*2);
    if (!clean) return;
    for (int i=0;i<n && count<room;i++) {
        WCHAR c=src[i];
        if (c=='\t') c=' ';
        if (c<' ' && c!='\n') continue;
        if (IS_HIGH_SURROGATE(c) && count+1==room) break;
        clean[count++]=c;
    }
    if (count) replace(lo(),hi(),clean,count);
    if (clean!=short_text) mem_free(clean);
}

static int start_of(int i) { while (i && BUF[i-1]!='\n') i--; return i; }
static int end_of(int i) { while (i<LEN && BUF[i]!='\n') i++; return i; }

static COLORREF cref(int c) { return RGB(c>>16,c>>8,c); }
static int width(HDC dc,const WCHAR *s,int n)
{
    SIZE sz={0};
    if (n) GetTextExtentPoint32W(dc,s,n,&sz);
    return sz.cx;
}

typedef struct {
    Formats *f;
    int run;
} Reader;
static Run read_run(Reader *r,int i,int end)
{
    if (r->f) {
        while (r->f->runs[r->run].end<=i) r->run++;
        Run v=r->f->runs[r->run];
        v.end=MINI(v.end,end);
        return v;
    }
    int j=i+1;
    while (j<end && same(live[j],live[i])) j++;
    return (Run){j,live[i]};
}

static LOGFONTW *fonts;
static unsigned font_count;

/* GDI's font-specific strike position is often too low for capitals or
 * CJK text. Center a single stroke on the visible glyph ink of this run. */
static void strike_line(HDC dc,int x,int y,int w,const TEXTMETRICW *tm,
                        const WCHAR *s,int n,COLORREF color,const RECT *selection)
{
    static const MAT2 identity={{0,1},{0,0},{0,0},{0,1}};
    int top=tm->tmHeight,bottom=0;
    for (int i=0;i<n;i++) {
        GLYPHMETRICS gm;
        if (s[i]<=' ' || (i && s[i]==s[i-1]) || IS_HIGH_SURROGATE(s[i]) || IS_LOW_SURROGATE(s[i])) continue;
        if (GetGlyphOutlineW(dc,s[i],GGO_METRICS,&gm,0,NULL,&identity)==GDI_ERROR ||
            !gm.gmBlackBoxY) continue;
        int t=tm->tmAscent-gm.gmptGlyphOrigin.y;
        top=MINI(top,t);
        bottom=MAXI(bottom,t+(int)gm.gmBlackBoxY);
    }
    if (bottom<=top) { top=0; bottom=tm->tmHeight; }
    int thick=MAXI(1,(tm->tmHeight+9)/18);
    int mid=y+(top+bottom-thick+1)/2;
    RECT line={x,mid,x+w,mid+thick},highlight;
    SetBkColor(dc,color);
    ExtTextOutW(dc,x,mid,ETO_OPAQUE,&line,NULL,0,NULL);
    if (selection && IntersectRect(&highlight,&line,selection)) {
        SetBkColor(dc,RGB(255,255,255));
        ExtTextOutW(dc,x,mid,ETO_OPAQUE,&highlight,NULL,0,NULL);
    }
}

/* Shared baseline, hit testing and painting for live text and committed output.
 * The caller's DC can be a clipped band with a translated viewport. */
typedef struct { RECT box; POINT caret; int height, hit, max_height; } Layout;
static Layout layout(const WCHAR *s,int n,POINT pos,int key,HDC draw,const POINT *hit)
{
    bool edit=(s==BUF);
    Reader reader={edit || !n ? NULL : formats(s,n)};
    Layout out={{pos.x,pos.y,pos.x+1,pos.y},pos,1,0};
    HDC dc=draw ? draw : MDC;
    int saved=SaveDC(dc);
    if (draw) SetBkMode(dc,TRANSPARENT);
    HGDIOBJ original=GetCurrentObject(dc,OBJ_FONT);
    for (int first=0;first<=n;) {
        int end=first, top=out.box.bottom, asc=0,desc=0;
        while (end<n && s[end]!='\n') end++;
        Reader scan=reader;
        int i=first;
        do {
            Run v=i<end ? read_run(&scan,i,end) : n ?
                read_run(&scan,i<n?i:i-1,n) : (Run){0,{key,0}};
            SelectObject(dc,original);
            SelectObject(dc,get_font(v.style.key,false));
            TEXTMETRICW tm={0};
            GetTextMetricsW(dc,&tm);
            asc=MAXI(asc,tm.tmAscent);
            desc=MAXI(desc,tm.tmDescent);
            i=v.end;
        } while (i<end);
        int h=MAXI(1,asc+desc), x=pos.x;
        out.max_height=MAXI(out.max_height,h);
        bool caret=edit && CUR>=first && CUR<=end;
        bool target=hit && hit->y>=top && hit->y<top+h;
        if (caret) { out.caret=(POINT){x,top}; out.height=h; }
        if (target) out.hit=first;
        for (i=first;i<end;) {
            Run v=read_run(&reader,i,end);
            SelectObject(dc,original);
            SelectObject(dc,get_font(v.style.key,false));
            int w=width(dc,s+i,v.end-i);
            if (caret && CUR>=i && CUR<=v.end)
                out.caret.x=x+width(dc,s+i,CUR-i);
            if (target && hit->x>=x) {
                int fit=0, dx=hit->x-x;
                SIZE sz;
                if (dx>=w) fit=v.end-i;
                else GetTextExtentExPointW(dc,s+i,v.end-i,dx,&fit,NULL,&sz);
                int at=i+fit;
                if (at<v.end && at>i && IS_SURROGATE_PAIR(s[at-1],s[at])) at--;
                if (at<v.end) {
                    int j=next(at);
                    if (dx*2>=width(dc,s+i,at-i)+width(dc,s+i,j-i)) at=j;
                }
                out.hit=at;
            }
            if (draw) {
                TEXTMETRICW tm;
                GetTextMetricsW(dc,&tm);
                int y=top+asc-tm.tmAscent;
                SetTextColor(dc,cref(v.style.color));
                TextOutW(dc,x,y,s+i,v.end-i);
                int a=MAXI(i,lo()), b=MINI(v.end,hi());
                RECT sel={0};
                if (edit && a<b) {
                    sel=(RECT){x+width(dc,s+i,a-i),top,x+width(dc,s+i,b-i),top+h};
                    SetBkColor(dc,RGB(29,101,207));
                    SetTextColor(dc,RGB(255,255,255));
                    ExtTextOutW(dc,x,y,ETO_CLIPPED|ETO_OPAQUE,&sel,s+i,v.end-i,NULL);
                }
                unsigned id=(unsigned)v.style.key>>16;
                if (id && id<=font_count && fonts[id-1].lfStrikeOut)
                    strike_line(dc,x,y,w,&tm,s+i,v.end-i,cref(v.style.color),edit && a<b ? &sel : NULL);
            }
            x+=w;
            i=v.end;
        }
        if (draw && edit && lo()<=end && hi()>end) {
            RECT nl={x,top,x+MAXI(2,h/6),top+h};
            SetBkColor(dc,RGB(29,101,207));
            ExtTextOutW(dc,x,top,ETO_OPAQUE,&nl,NULL,0,NULL);
        }
        out.box.right=MAXI(out.box.right,x);
        out.box.bottom+=h;
        first=end+1;
    }
    if (hit && hit->y>=out.box.bottom) out.hit=n;
    if (saved) RestoreDC(dc,saved);
    else SelectObject(dc,original);
    return out;
}

RECT rich_box(const WCHAR *s,int n,POINT pos,int key,POINT *caret,int *height)
{
    Layout l=layout(s,n,pos,key,NULL,NULL);
    if (caret) *caret=l.caret;
    if (height) *height=l.height;
    return l.box;
}

/* Damage bounds allow for italic overhang even when the biggest font is
 * not the first run. Keep hit testing and the edit frame at logical size. */
RECT rich_bounds(const WCHAR *s,int n,POINT pos,int key)
{
    Layout l=layout(s,n,pos,key,NULL,NULL);
    InflateRect(&l.box,l.max_height/3,2);
    return l.box;
}

void rich_draw(HDC dc,const WCHAR *s,int n,POINT pos,int key,int color)
{
    if (n) layout(s,n,pos,key,dc,NULL);
}

int rich_hit(POINT p)
{
    if (!ACTIVE) return 0;
    RECT box=rich_box(BUF,LEN,POS,typing().key,NULL,NULL);
    int pad=(int)(4 * *(float *)(O+OV_S)+.5f);
    InflateRect(&box,pad,pad);
    return PtInRect(&box,p);
}

int text_click(POINT p)
{
    if (!ACTIVE) return 0;
    Layout l=layout(BUF,LEN,POS,typing().key,NULL,&p);
    int pad=(int)(4 * *(float *)(O+OV_S)+.5f);
    InflateRect(&l.box,pad,pad);
    if (!PtInRect(&l.box,p)) return 0;
    p.y=CLAMPI(p.y,POS.y,l.box.bottom-pad-1);
    if (p.y==POS.y || p.y==l.box.bottom-pad-1)
        l=layout(BUF,LEN,POS,typing().key,NULL,&p);
    move_to(l.hit,GetKeyState(VK_SHIFT)<0);
    if (*(HCURSOR *)(O+OV_C_IBEAM)) SetCursor(*(HCURSOR *)(O+OV_C_IBEAM));
    return 1;
}

void text_drag(POINT p)
{
    if (!ACTIVE) return;
    int i=layout(BUF,LEN,POS,typing().key,NULL,&p).hit;
    if (i!=CUR) move_to(i,true);
}

/* Undo snapshots store immutable ids, never pointers into the growing table.
 * Keep the pixel size in the low word for the existing measurement/font caches. */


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
    lf.lfStrikeOut = FALSE; /* drawn explicitly with the selection and output */
    return CreateFontIndirectW(&lf);
}

static uint8_t *picked_text(void)
{
    int i = V(OV_PICK);
    if (i < 0 || i >= V(OV_NANN)) return NULL;
    uint8_t *a = *(uint8_t **)(O + OV_ANN) + i * AN_BYTES;
    return AT(a, AN_TOOL) == T_TEXT ? a : NULL;
}


static Style current(void)
{
    if (ACTIVE) return typing();
    uint8_t *a=picked_text();
    if (a) return (Style){AT(a,AN_SIZE)|AT(a,AN_FONT),AT(a,AN_COLOR)};
    int px=V(OV_DEFAULT_TEXT_PX);
    if (!px) px=tool_px(T_TEXT,V(OV_SIZE_IDX));
    return (Style){px|V(OV_DEFAULT_FONT),kColors[V(OV_COLOR_IDX)]};
}

static Formats *annotation_runs(uint8_t *a)
{
    return formats(*(WCHAR **)(a+AN_TEXT),AT(a,AN_NTEXT));
}

int text_mixed(void)
{
    if (ACTIVE) {
        for (int i=lo()+1;i<hi();i++)
            if ((live[i].key^live[lo()].key)&65535) return 1;
    } else {
        uint8_t *a=picked_text();
        if (a) {
            Formats *f=annotation_runs(a);
            for (int i=1;i<f->count;i++)
                if ((f->runs[i].style.key^f->runs[0].style.key)&65535) return 1;
        }
    }
    return 0;
}

/* Anchor the scale to the first run, but always round from the original
 * sizes. Clamp the whole group before any run would exceed 6..256 px. */
static int scale_limit(Formats *f,int px)
{
    int base=f->runs[0].base,small=base,large=base;
    for (int i=1;i<f->count;i++) {
        small=MINI(small,f->runs[i].base);
        large=MAXI(large,f->runs[i].base);
    }
    return CLAMPI(px,(6*base+small-1)/small,256*base/large);
}

static int scaled(Formats *f,int i,int px)
{
    int base=f->runs[0].base;
    return (f->runs[i].base*px+base/2)/base;
}

static RECT text_rect(uint8_t *a)
{
    return rich_box(*(WCHAR **)(a+AN_TEXT),AT(a,AN_NTEXT),**(POINT **)(a+AN_PT),
                    AT(a,AN_SIZE)|AT(a,AN_FONT),NULL,NULL);
}

int text_handle_hit(POINT p)
{
    uint8_t *a=picked_text();
    if (!a || ACTIVE) return 0;
    RECT r=text_rect(a);
    float scale=*(float *)(O+OV_S);
    int pad=(int)(4*scale+.5f),tol=(int)(7*scale+.5f);
    int dx=p.x-r.right-pad,dy=p.y-r.bottom-pad;
    return dx>=-tol && dx<=tol && dy>=-tol && dy<=tol ? EDGE_R|EDGE_B : 0;
}

void text_resize(uint8_t *a,int dx,int dy)
{
    uint8_t *original=O+OV_ORIG;
    RECT r=text_rect(original);
    double w=r.right-r.left,h=r.bottom-r.top;
    double factor=1+(w*dx+h*dy)/(w*w+h*h);
    Formats *f=annotation_runs(a);
    int px=scale_limit(f,(int)(AT(original,AN_SIZE)*factor+.5));
    for (int i=0;i<f->count;i++)
        f->runs[i].style.key=(f->runs[i].style.key&~65535)|scaled(f,i,px);
    AT(a,AN_SIZE)=px;
}

static int common_flags(void);
int text_visual(void)
{
    static int previous,serial,previous_bits;
    int key=current().key;
    int bits=common_flags()|(text_mixed()<<4);
    if (bits!=previous_bits) { previous_bits=bits; serial=(serial+1)&0xffff; }
    if (key!=previous) { previous=key; serial=(serial+1)&0xffff; }
    return serial;
}

static LOGFONTW face(Style s)
{
    unsigned id=(unsigned)s.key>>16;
    LOGFONTW lf={0};
    if (id && id<=font_count) lf=fonts[id-1];
    else GetObjectW(get_font(s.key,false),sizeof lf,&lf);
    lf.lfHeight=-(s.key&65535);
    return lf;
}

static int flags(Style s)
{
    LOGFONTW lf=face(s);
    return (lf.lfWeight>=FW_BOLD) | (!!lf.lfItalic<<1) |
           (!!lf.lfUnderline<<2) | (!!lf.lfStrikeOut<<3);
}

typedef struct { int action, value; LOGFONTW font; } Change;
static Style modify(Style s,const Change *c)
{
    if (c->action==B_COLOR) s.color=c->value;
    else if (c->action==B_TEXT_SIZE) s.key=(s.key&~65535)|c->value;
    else {
        LOGFONTW lf=face(s);
        switch (c->action) {
        case B_BOLD: lf.lfWeight=c->value?FW_BOLD:FW_NORMAL; break;
        case B_ITALIC: lf.lfItalic=c->value; break;
        case B_UNDERLINE: lf.lfUnderline=c->value; break;
        case B_STRIKE: lf.lfStrikeOut=c->value; break;
        case B_FONT:
            lstrcpynW(lf.lfFaceName,c->font.lfFaceName,LF_FACESIZE);
            lf.lfCharSet=c->font.lfCharSet;
            break;
        default:
            lf=c->font;
            s.key=c->value;
        }
        int id=intern_font(lf);
        if (id) s.key=id|(s.key&65535);
    }
    return s;
}

static void apply(const Change *c)
{
    Style result=modify(current(),c);
    if (ACTIVE) {
        record();
        Style last={0}, replacement={0};
        for (int i=lo();i<hi();i++) {
            if (!same(last,live[i])) {
                last=live[i];
                replacement=modify(last,c);
            }
            live[i]=replacement;
        }
        set_typing(result);
        changed();
    } else {
        uint8_t *a=picked_text();
        if (a) {
            Formats *f=annotation_runs(a);
            bool resize=c->action==B_TEXT_SIZE || c->action==0;
            int px=resize ? scale_limit(f,result.key&65535) : AT(a,AN_SIZE);
            if (c->action==B_TEXT_SIZE && px==AT(a,AN_SIZE)) return;
            result.key=(result.key&~65535)|px;
            uint64_t copy[AN_BYTES/8];
            if (!anno_copy(copy,a) || !op_push(OP_EDIT,V(OV_PICK),copy)) return;
            int count=0;
            for (int i=0;i<f->count;i++) {
                Run v=f->runs[i];
                v.style=modify(v.style,c);
                if (resize) v.style.key=(v.style.key&~65535)|scaled(f,i,px);
                if (count && f->runs[count-1].base==v.base && same(f->runs[count-1].style,v.style)) count--;
                f->runs[count++]=v;
            }
            f->count=count;
            AT(a,AN_SIZE)=result.key&65535;
            AT(a,AN_FONT)=result.key&~65535;
            AT(a,AN_COLOR)=result.color;
            canvas_rebuild();
        }
        V(OV_ACT_VER)++;
    }
    if (c->action==B_COLOR) {
        for (int i=0;i<8;i++) if (kColors[i]==result.color) V(OV_COLOR_IDX)=i;
    } else {
        V(OV_DEFAULT_FONT)=result.key&~65535;
        V(OV_DEFAULT_TEXT_PX)=result.key&65535;
    }
}

/* A mixed selection is toggled on as a group. Only an entirely bold
 * selection, for example, is toggled off by Ctrl+B. */
static int common_flags(void)
{
    int bits=flags(current());
    if (ACTIVE) {
        int last=typing().key;
        for (int i=lo();i<hi() && bits;i++) {
            if (live[i].key==last) continue;
            bits&=flags(live[i]);
            last=live[i].key;
        }
    } else {
        uint8_t *a=picked_text();
        if (a) {
            Formats *f=formats(*(WCHAR **)(a+AN_TEXT),AT(a,AN_NTEXT));
            for (int i=1;i<f->count && bits;i++) bits&=flags(f->runs[i].style);
        }
    }
    return bits;
}

static void toggle(int action)
{
    int mask=1<<(action-B_BOLD);
    apply(&(Change){action,!(common_flags()&mask)});
}

static void copy_selection(bool cut)
{
    int a=lo(), b=hi();
    if (a==b) return;
    WCHAR *s=mem_alloc((2*(b-a)+1)*sizeof(WCHAR));
    if (!s) return;
    int j=0;
    for (int i=a;i<b;i++) {
        if (BUF[i]=='\n') s[j++]='\r';
        s[j++]=BUF[i];
    }
    if (clip_put_text(OWNER,s) && cut) replace(a,b,NULL,0);
    mem_free(s);
}

int text_key(int key,int ctrl,int shift)
{
    int i=CUR, a=lo(), b=hi();
    if (ctrl) {
        switch (key) {
        case 'A': anchor=0; move_to(LEN,true); return 1;
        case 'C': case 'X': copy_selection(key=='X'); return 1;
        case 'V': text_paste(); return 1;
        case 'B': toggle(B_BOLD); return 1;
        case 'I': toggle(B_ITALIC); return 1;
        case 'U': toggle(B_UNDERLINE); return 1;
        case 'Z': if (!shift) { history(&past,&future); return 1; }
            /* fall through */
        case 'Y': history(&future,&past); return 1;
        }
    }
    switch (key) {
    case VK_LEFT: i=!shift && a!=b ? a : prev(i); break;
    case VK_RIGHT: i=!shift && a!=b ? b : next(i); break;
    case VK_HOME: i=ctrl ? 0 : start_of(i); break;
    case VK_END: i=ctrl ? LEN : end_of(i); break;
    case VK_UP: case VK_DOWN: {
        Layout l=layout(BUF,LEN,POS,typing().key,NULL,NULL);
        POINT pt=l.caret;
        pt.y+=key==VK_UP ? -1 : l.height;
        if (pt.y<POS.y || pt.y>=l.box.bottom) return 1;
        i=layout(BUF,LEN,POS,typing().key,NULL,&pt).hit;
        break;
    }
    case VK_BACK: case VK_DELETE:
        if (a==b) {
            if (key==VK_BACK) a=prev(i);
            else b=next(i);
        }
        if (a<b) replace(a,b,NULL,0);
        return 1;
    default: return 0;
    }
    move_to(i,shift);
    return 1;
}

void text_wheel(int delta)
{
    int px=current().key&65535;
    px+=delta*2;
    apply(&(Change){B_TEXT_SIZE,CLAMPI(px,6,256)});
}

static int popup(HMENU menu)
{
    POINT p=*(POINT *)(O+OV_CUR);
    ClientToScreen(OWNER,&p);
    int id=TrackPopupMenu(menu,TPM_RETURNCMD|TPM_NONOTIFY|TPM_RIGHTBUTTON,p.x,p.y,0,OWNER,NULL);
    DestroyMenu(menu);
    return id;
}

static INT_PTR CALLBACK size_proc(HWND dlg,UINT msg,WPARAM wp,LPARAM lp)
{
    if (msg==WM_INITDIALOG) {
        SetWindowTextW(dlg,T(TIP_TEXT_SIZE));
        RECT r={6,5,65,21};
        MapDialogRect(dlg,&r);
        HWND edit=CreateWindowExW(WS_EX_CLIENTEDGE,L"EDIT",NULL,WS_CHILD|WS_VISIBLE|WS_TABSTOP|ES_NUMBER,
            r.left,r.top,r.right-r.left,r.bottom-r.top,dlg,(HMENU)100,NULL,NULL);
        HWND ok=CreateWindowW(L"BUTTON",L"OK",WS_CHILD|WS_VISIBLE|WS_TABSTOP|BS_DEFPUSHBUTTON,
            r.right+r.left,r.top,r.right-r.left,r.bottom-r.top,dlg,(HMENU)IDOK,NULL,NULL);
        SendMessageW(edit,WM_SETFONT,(WPARAM)GetStockObject(DEFAULT_GUI_FONT),TRUE);
        SendMessageW(ok,WM_SETFONT,(WPARAM)GetStockObject(DEFAULT_GUI_FONT),TRUE);
        SetDlgItemInt(dlg,100,(UINT)lp,FALSE);
        SendMessageW(edit,EM_SETLIMITTEXT,3,0);
        SendMessageW(edit,EM_SETSEL,0,-1);
        SetFocus(edit);
        return FALSE;
    }
    if (msg==WM_COMMAND && LOWORD(wp)==IDOK) {
        int px=GetDlgItemInt(dlg,100,NULL,FALSE);
        if (px>=6 && px<=256) EndDialog(dlg,px);
        else { MessageBeep(MB_ICONWARNING); SendDlgItemMessageW(dlg,100,EM_SETSEL,0,-1); }
        return TRUE;
    }
    if (msg==WM_CLOSE || (msg==WM_COMMAND && LOWORD(wp)==IDCANCEL)) {
        EndDialog(dlg,0);
        return TRUE;
    }
    return FALSE;
}

static int size_menu(int px)
{
    HMENU menu=CreatePopupMenu();
    if (!menu) return 0;
    const int sizes[]={10,12,14,16,18,20,22,24,28,32,36,40,48,56,64,72,96};
    for (int i=0;i<COUNTOF(sizes);i++) {
        WCHAR label[16];
        wsprintfW(label,L"%d px",sizes[i]);
        AppendMenuW(menu,MF_STRING|(px==sizes[i]?MF_CHECKED:0),sizes[i],label);
    }
    AppendMenuW(menu,MF_SEPARATOR,0,NULL);
    AppendMenuW(menu,MF_STRING,1,T(TEXT_CUSTOM));
    int id=popup(menu);
    if (id!=1 || !O[OV_ACTIVE]) return id;
    struct { DLGTEMPLATE d; WORD empty[3]; } dlg={0};
    dlg.d.style=WS_POPUP|WS_CAPTION|WS_SYSMENU|DS_MODALFRAME|DS_CENTER;
    dlg.d.cx=137;
    dlg.d.cy=26;
    return (int)DialogBoxIndirectParamW(GetModuleHandleW(NULL),&dlg.d,OWNER,size_proc,px);
}

typedef struct { LOGFONTW *items; int n,cap; } Faces;
static int CALLBACK add_face(const LOGFONTW *lf,const TEXTMETRICW *tm,DWORD type,LPARAM data)
{
    if (lf->lfFaceName[0]=='@') return 1;
    Faces *f=(Faces *)data;
    int i=0;
    for (;i<f->n;i++) {
        int cmp=lstrcmpiW(lf->lfFaceName,f->items[i].lfFaceName);
        if (!cmp) return 1;
        if (cmp<0) break;
    }
    if (f->n==f->cap) {
        int cap=f->cap+128;
        LOGFONTW *p=mem_grow(f->items,cap*sizeof(*p));
        if (!p) return 0;
        f->items=p;
        f->cap=cap;
    }
    memmove(f->items+i+1,f->items+i,(f->n-i)*sizeof(*lf));
    f->items[i]=*lf;
    f->n++;
    return 1;
}

/* A menu can grow taller than the monitor. Use a bounded, focusable system
 * list instead, keeping the normal scrollbar and keyboard navigation. */
static HWND face_list(Faces *f,const LOGFONTW *lf,RECT anchor,HFONT font)
{
    MONITORINFO mi={sizeof mi};
    if (!GetMonitorInfoW(MonitorFromRect(&anchor,MONITOR_DEFAULTTONEAREST),&mi)) return NULL;
    RECT work=mi.rcWork;
    int width=MAXI(anchor.right-anchor.left,2*(anchor.bottom-anchor.top));
    HWND list=CreateWindowExW(WS_EX_TOOLWINDOW|WS_EX_TOPMOST,L"LISTBOX",NULL,
        WS_POPUP|WS_BORDER|WS_VSCROLL|LBS_NOINTEGRALHEIGHT|LBS_HASSTRINGS,
        0,0,width,100,OWNER,NULL,GetModuleHandleW(NULL),NULL);
    if (!list) return NULL;
    SendMessageW(list,WM_SETFONT,(WPARAM)font,FALSE);
    int row=(int)SendMessageW(list,LB_GETITEMHEIGHT,0,0);
    if (row<1) { DestroyWindow(list); return NULL; }
    int below=work.bottom-anchor.bottom, above=anchor.top-work.top;
    int rows=CLAMPI((MAXI(above,below)-4)/row,1,12);
    int height=rows*row+2;
    width=MAXI(width,14*row);
    width=MINI(width,work.right-work.left);
    int x=CLAMPI(anchor.left,work.left,work.right-width);
    int y=below>=height ? anchor.bottom : anchor.top-height;
    MoveWindow(list,x,CLAMPI(y,work.top,work.bottom-height),width,height,FALSE);
    int selected=0;
    SendMessageW(list,LB_ADDSTRING,0,(LPARAM)T(TIP_FONT));
    for (int i=0;i<f->n;i++) {
        WCHAR *name=f->items[i].lfFaceName;
        if (SendMessageW(list,LB_ADDSTRING,0,(LPARAM)name)!=i+1) {
            DestroyWindow(list);
            return NULL;
        }
        if (!lstrcmpiW(name,lf->lfFaceName)) selected=i+1;
    }
    SendMessageW(list,LB_SETCURSEL,selected,0);
    SendMessageW(list,LB_SETTOPINDEX,MAXI(0,selected-rows/2),0);
    return list;
}

static void face_scroll(HWND list,int *pending,int delta)
{
    *pending+=delta;
    int ticks=*pending/WHEEL_DELTA;
    *pending%=WHEEL_DELTA;
    if (!ticks) return;
    int top=(int)SendMessageW(list,LB_GETTOPINDEX,0,0);
    int count=(int)SendMessageW(list,LB_GETCOUNT,0,0);
    int row=(int)SendMessageW(list,LB_GETITEMHEIGHT,0,0);
    RECT rc;
    GetClientRect(list,&rc);
    int page=MAXI(1,rc.bottom/row);
    UINT lines=3;
    SystemParametersInfoW(SPI_GETWHEELSCROLLLINES,0,&lines,0);
    int step=lines==WHEEL_PAGESCROLL ? page : CLAMPI((int)lines,1,page);
    int limit=MAXI(0,count-page);
    SendMessageW(list,LB_SETTOPINDEX,CLAMPI(top-ticks*step,0,limit),0);
}

#ifndef QA_FONT_DIALOG
static int face_menu(LOGFONTW *lf)
{
    LOGFONTW query={0};
    query.lfCharSet=DEFAULT_CHARSET;
    Faces f={0};
    EnumFontFamiliesExW(MDC,&query,add_face,(LPARAM)&f,0);
    struct Item { int id; RECT r; } items[40];
    extern int tb_items(void *,void *);
    int count=tb_items(O+OV_VIS,items);
    POINT p=*(POINT *)(O+OV_CUR);
    RECT anchor={p.x,p.y,p.x+1,p.y+1};
    for (int i=0;i<count;i++) if (items[i].id==B_FONT) anchor=items[i].r;
    MapWindowPoints(OWNER,NULL,(POINT *)&anchor,2);
    int px=(int)(16*dpi_scale_at((POINT){anchor.left,anchor.top})+.5f);
    HFONT font=CreateFontW(-px,0,0,0,FW_NORMAL,0,0,0,DEFAULT_CHARSET,0,0,0,0,T(FONT));
    HWND list=face_list(&f,lf,anchor,font);
    int id=0,pending=0;
    if (list) {
        ShowWindow(list,SW_SHOW);
        SetFocus(list);
        MSG msg;
        while (O[OV_ACTIVE] && GetFocus()==list) {
            int result=GetMessageW(&msg,NULL,0,0);
            if (!result) PostQuitMessage((int)msg.wParam);
            if (result<=0) break;
            if (msg.message==WM_MOUSEWHEEL && (msg.hwnd==list || msg.hwnd==OWNER)) {
                face_scroll(list,&pending,GET_WHEEL_DELTA_WPARAM(msg.wParam));
                continue;
            }
            if (msg.message==WM_KEYDOWN && msg.hwnd==list) {
                if (msg.wParam==VK_ESCAPE) break;
                if (msg.wParam==VK_RETURN) {
                    id=1+(int)SendMessageW(list,LB_GETCURSEL,0,0);
                    break;
                }
            }
            if (msg.hwnd==OWNER && (msg.message==WM_LBUTTONDOWN || msg.message==WM_RBUTTONDOWN))
                break;
            bool accept=msg.hwnd==list && msg.message==WM_LBUTTONUP;
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
            if (accept) {
                LRESULT hit=SendMessageW(list,LB_ITEMFROMPOINT,0,msg.lParam);
                if (!HIWORD(hit)) id=1+LOWORD(hit);
                break;
            }
        }
        bool restore=GetFocus()==list;
        DestroyWindow(list);
        if (restore && O[OV_ACTIVE]) SetFocus(OWNER);
    }
    if (font) DeleteObject(font);
    if (id>=2 && id<f.n+2) *lf=f.items[id-2];
    else if (id!=1) id=0;
    mem_free(f.items);
    return id;
}
#else
int qa_font_scroll(void)
{
    Faces f={0};
    LOGFONTW query={0};
    query.lfCharSet=DEFAULT_CHARSET;
    EnumFontFamiliesExW(MDC,&query,add_face,(LPARAM)&f,0);
    HWND list=face_list(&f,&query,(RECT){30,40,150,70},GetStockObject(DEFAULT_GUI_FONT));
    mem_free(f.items);
    if (!list) return 0;
    int pending=0;
    face_scroll(list,&pending,-60);
    int start=(int)SendMessageW(list,LB_GETTOPINDEX,0,0);
    face_scroll(list,&pending,-60);
    int down=(int)SendMessageW(list,LB_GETTOPINDEX,0,0);
    face_scroll(list,&pending,120);
    int up=(int)SendMessageW(list,LB_GETTOPINDEX,0,0);
    int selected=(int)SendMessageW(list,LB_GETCURSEL,0,0);
    DestroyWindow(list);
    return !start && down>0 && !up && !selected;
}
#endif

static void choose_text_font(void)
{
    Style before=current();
    LOGFONTW lf=face(before);
    int version=V(OV_ACT_VER);
#ifndef QA_FONT_DIALOG
    int id=face_menu(&lf);
    if (!O[OV_ACTIVE] || V(OV_ACT_VER)!=version) return;
    if (!id) { if (ACTIVE) changed(); return; }
    if (id!=1) {
        apply(&(Change){B_FONT,0,lf});
        return;
    }
#endif
    CHOOSEFONTW cf={sizeof cf};
    cf.hwndOwner=OWNER;
    cf.lpLogFont=&lf;
    cf.Flags=CF_SCREENFONTS|CF_INITTOLOGFONTSTRUCT|CF_NOVERTFONTS|CF_LIMITSIZE|CF_FORCEFONTEXIST;
    cf.nSizeMin=6;
    cf.nSizeMax=144;
#ifdef QA_FONT_DIALOG
    extern BOOL qa_choose_font(CHOOSEFONTW *);
    BOOL ok=qa_choose_font(&cf);
#else
    typedef BOOL (WINAPI *Choose)(LPCHOOSEFONTW);
    HMODULE dll=LoadLibraryExW(L"comdlg32.dll",NULL,LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!dll) return;
    Choose choose=(Choose)(void *)GetProcAddress(dll,"ChooseFontW");
    BOOL ok=choose && choose(&cf);
    FreeLibrary(dll);
#endif
    if (!O[OV_ACTIVE] || V(OV_PHASE)!=PH_EDIT || version!=V(OV_ACT_VER)) return;
    if (ok && lf.lfHeight<0) apply(&(Change){0,-lf.lfHeight,lf});
    else if (ACTIVE) changed();
}

int text_button(int id)
{
    if (ACTIVE && (id==B_UNDO || id==B_REDO)) {
        text_key(id==B_UNDO?'Z':'Y',1,0);
        return 1;
    }
    if (prop_tool()!=T_TEXT) return 0;
    if (id==B_FONT) choose_text_font();
    else if (id==B_TEXT_SIZE) {
        int version=V(OV_ACT_VER);
        int px=size_menu(current().key&65535);
        if (!O[OV_ACTIVE] || version!=V(OV_ACT_VER)) return 1;
        if (px>=6 && px<=256) apply(&(Change){B_TEXT_SIZE,px});
        else if (ACTIVE) changed();
    } else if (id>=B_BOLD && id<=B_STRIKE) toggle(id);
    else if (id>=B_COLOR && id<B_COLOR+8) apply(&(Change){B_COLOR,kColors[id-B_COLOR]});
    else if (id>=B_SIZE && id<B_SIZE+3) apply(&(Change){B_TEXT_SIZE,tool_px(T_TEXT,id-B_SIZE)});
    else return 0;
    return 1;
}

int text_button_on(int id) { return !!(common_flags()&(1<<(id-B_BOLD))); }

/* Rasterize the button labels into a reusable mask, including in software-only
 * previews where the overlay band DC is unavailable. */
void text_icon(const Surf *s,const RECT *r,int id,uint32_t color)
{
    static Img mask;
    int w=r->right-r->left,h=r->bottom-r->top;
    if (mask.w<w || mask.h<h) {
        int mw=MAXI(w,mask.w),mh=MAXI(h,mask.h);
        if (mask.bmp) img_destroy(&mask);
        if (!img_create(&mask,mw,mh)) return;
    }
    Style style=current();
    LOGFONTW lf=face(style);
    WCHAR label[LF_FACESIZE];
    bool drop=id==B_FONT || id==B_TEXT_SIZE;
    if (id==B_FONT) {
        const WCHAR *name=lf.lfFaceName;
        if (!lstrcmpiW(name,L"Microsoft YaHei UI") && (lang_choice()==LG_AUTO?lang_system():lang_choice())==LG_ZH_CN) name=L"微软雅黑 UI";
        lstrcpynW(label,name,LF_FACESIZE);
    }
    else if (id==B_TEXT_SIZE && text_mixed()) lstrcpynW(label,T(TEXT_MIXED),LF_FACESIZE);
    else if (id==B_TEXT_SIZE) wsprintfW(label,L"%d",style.key&65535);
    else { label[0]=L"BIUS"[id-B_BOLD]; label[1]=0; }
    int pad=MAXI(2,h/6);
    RECT box={pad,0,w-(drop?pad*3:pad),h};
    HFONT font=CreateFontW(-(drop?h*43/100:h*55/100),0,0,0,id==B_BOLD?FW_BOLD:FW_NORMAL,
        id==B_ITALIC,id==B_UNDERLINE,0,DEFAULT_CHARSET,0,0,ANTIALIASED_QUALITY,0,T(FONT));
    HGDIOBJ old=SelectObject(mask.dc,font);
    PatBlt(mask.dc,0,0,w,h,BLACKNESS);
    SetTextColor(mask.dc,RGB(255,255,255));
    SetBkMode(mask.dc,TRANSPARENT);
    DrawTextW(mask.dc,label,-1,&box,DT_CENTER|DT_VCENTER|DT_SINGLELINE|DT_END_ELLIPSIS|DT_NOPREFIX);
    SelectObject(mask.dc,old);
    DeleteObject(font);
    GdiFlush();
    RECT clip;
    if (!IntersectRect(&clip,r,&s->clip)) return;
    for (int y=clip.top;y<clip.bottom;y++) for (int x=clip.left;x<clip.right;x++) {
        unsigned a=mask.px[(y-r->top)*mask.w+x-r->left]&255;
        if (!a) continue;
        uint32_t *dst=surf_at(s,x,y), back=*dst, value=0;
        for (int shift=0;shift<=16;shift+=8)
            value|=((((color>>shift)&255)*a+((back>>shift)&255)*(255-a))/255)<<shift;
        *dst=value;
    }
    if (id==B_STRIKE) {
        float cy=(r->top+r->bottom)*.5f;
        d_line(s,r->left+w*.29f,cy,r->right-w*.29f,cy,MAXI(1.f,h*.046f),color,255);
    }
    if (drop) {
        float x=r->right-pad*1.7f,y=r->top+h*.5f,u=h*.085f;
        d_line(s,x-u,y-u*.5f,x,y+u*.5f,u*.6f,color,255);
        d_line(s,x,y+u*.5f,x+u,y-u*.5f,u*.6f,color,255);
    }
}
