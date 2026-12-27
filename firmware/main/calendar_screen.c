#include "calendar_screen.h"
#include "calendar_assets.h"
#include <stdio.h>
#include <string.h>

#define COUNT(a) (sizeof(a)/sizeof((a)[0]))
#define HK_OFFSET (8 * 3600)
enum { BLACK=0, WHITE=1, YELLOW=2, RED=3, BLUE=5, GREEN=6 };
typedef struct {
    uint8_t *raw;
    int width, height, orientation;
} canvas_t;

uint32_t calendar_until_midnight(time_t now)
{
    return 86400 - (now + HK_OFFSET) % 86400;
}

static void pixel(canvas_t *c, int x, int y, int color)
{
    if ((unsigned)x >= c->width || (unsigned)y >= c->height) return;
    int i = c->orientation < 2 ? x*720 + 719-y : 720*480-1-y*720-x;
    if (c->orientation & 1) i = 720*480-1-i;
    uint8_t *b = c->raw + i/2;
    *b = i&1 ? (*b & 240) | color : (*b & 15) | (color<<4);
}

static void box(canvas_t *c, int x, int y, int w, int h, int color)
{
    for (int j=0; j<h; ++j)
        for (int i=0; i<w; ++i) pixel(c,x+i,y+j,color);
}

static int next_glyph(const char **s)
{
    const unsigned char *p = (const unsigned char *)*s;
    unsigned code = *p++;
    if (code >= 192) {
        code &= code < 224 ? 31 : code < 240 ? 15 : 7;
        while ((*p & 192) == 128) code = (code<<6) | (*p++ & 63);
    }
    *s = (const char *)p;
    int lo=0, hi=COUNT(glyphs);
    while (lo<hi) {
        int mid=(lo+hi)/2;
        if (glyphs[mid].code < code) lo=mid+1;
        else hi=mid;
    }
    return lo < COUNT(glyphs) && glyphs[lo].code == code ? lo : '?' - ' ';
}

static void label(canvas_t *c, int x, int y, int size, int color, const char *s, int limit, bool left)
{
    int units=0;
    for (const char *p=s; *p;) units += glyphs[next_glyph(&p)].advance;
    if (!units) return;
    int width = (units*size+24)/48;
    if (width > limit) width=limit;
    if (!left) x -= width/2;
    int w=(56*width+units/2)/units, h=(56*size+24)/48;
    int offset=0;
    while (*s) {
        int g=next_glyph(&s);
        int origin=x+((2*offset+glyphs[g].advance)*width+units)/(2*units)-w/2;
        for (int j=0; j<h; ++j) {
            for (int i=0; i<w; ++i) {
                // Sample the glyph area so small strokes survive downscaling.
                int ink_count=0;
                for (int b=0;b<3;++b) {
                    int row=((6*j+2*b+1)*28/(3*h))*7;
                    for (int a=0;a<3;++a) {
                        int col=(6*i+2*a+1)*28/(3*w);
                        if (glyphs[g].bits[row+col/8] & (128>>(col%8))) ++ink_count;
                    }
                }
                if (ink_count>=4) pixel(c,origin+i,y-h/2+j,color);
            }
        }
        offset+=glyphs[g].advance;
    }
}

static void label_right(canvas_t *c, int x, int y, int size, int color, const char *s, int limit)
{
    int units=0;
    for (const char *p=s; *p;) units += glyphs[next_glyph(&p)].advance;
    if (!units) return;
    int width = (units*size+24)/48;
    if (width > limit) width = limit;
    label(c, x - width, y, size, color, s, limit, true);
}

static void draw_usage_bar(canvas_t *c, int x, int y, int bw, int bh, int pct, int fill)
{
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
    box(c, x, y, bw, bh, BLACK);
    if (bw > 2 && bh > 2) {
        box(c, x + 1, y + 1, bw - 2, bh - 2, WHITE);
        int fw = ((bw - 2) * pct + 50) / 100;
        if (fw > 0) box(c, x + 1, y + 1, fw, bh - 2, fill);
    }
}

static int ink(int weekday)
{
    return weekday==0 ? RED : BLACK;
}

static void format_agy_countdown(time_t now, int64_t target_ts, const char *fallback,
                                 char *out, size_t out_len)
{
    if (target_ts > 1700000000 && now > 1700000000) {
        int64_t diff = target_ts - (int64_t)now;
        if (diff <= 0) {
            strlcpy(out, "Reset", out_len);
            return;
        }
        int64_t mins = (diff + 30) / 60;
        int64_t days = mins / (24 * 60);
        int64_t hrs  = (mins % (24 * 60)) / 60;
        int64_t remm = mins % 60;
        if (days > 0) snprintf(out, out_len, "Reset in %lldd %lldh", (long long)days, (long long)hrs);
        else if (hrs > 0) snprintf(out, out_len, "Reset in %lldh %lldm", (long long)hrs, (long long)remm);
        else snprintf(out, out_len, "Reset in %lldm", (long long)(remm > 0 ? remm : 1));
        return;
    }
    strlcpy(out, fallback ? fallback : "", out_len);
}

static const char *lunar(int day, char *full, size_t len)
{
    int m=COUNT(months)-1;
    while (m>0 && months[m].start>day) --m;
    int d=day-months[m].start;
    if (d<0 || d>=30) return "";
    if (full) snprintf(full,len,"%s%s",months[m].name,lunar_days[d]);
    return d ? lunar_days[d] : months[m].name;
}

// Coordinates and colors mirror docs/calendar.js.
bool calendar_render(uint8_t *raw, time_t now, const calendar_config_t *cfg)
{
    time_t local=now+HK_OFFSET;
    struct tm t;
#ifdef _WIN32
    if (gmtime_s(&t,&local)) return false;
#else
    if (!gmtime_r(&local,&t)) return false;
#endif
    if (t.tm_year<125 || t.tm_year>200) return false;
    static const char *const names[]={"January","February","March","April","May","June",
                                     "July","August","September","October","November","December"};
    static const char *const week[]={"日","一","二","三","四","五","六"};
    static const int lengths[]={31,28,31,30,31,30,31,31,30,31,30,31};
    int year=t.tm_year+1900, today=t.tm_mday, month=t.tm_mon;
    int count=lengths[month]+(month==1 && year%4==0 && year!=2100);
    int first=(t.tm_wday+36-today)%7, rows=first+count>35 ? 6 : 5;
    int day_number=local/86400;
    const char *events[32]={0};
    int n=0;
    for (int i=0; i<COUNT(holidays); ++i) {
        if (holidays[i].date/100==year*100+month+1) {
            events[holidays[i].date%100]=holidays[i].name;
            ++n;
        }
    }
    bool p=cfg->orientation<2;
    int w=p?480:720, h=p?720:480;
    canvas_t canvas={raw,w,h,cfg->orientation}, *c=&canvas;
    memset(raw,0x11,720*480/2);
    int bg=(t.tm_wday==0 || events[today]) ? RED : BLUE, fg=WHITE;
    int agy_reset_day=0;
    if (cfg->usage_enabled && cfg->agy_wk_ts > 1700000000) {
        time_t rloc = (time_t)cfg->agy_wk_ts + HK_OFFSET;
        struct tm rt;
#ifdef _WIN32
        bool rok = (gmtime_s(&rt, &rloc) == 0);
#else
        bool rok = (gmtime_r(&rloc, &rt) != NULL);
#endif
        if (rok && (rt.tm_year + 1900) == year && rt.tm_mon == month) {
            agy_reset_day = rt.tm_mday;
        }
    }
    int header=p?114:76;
    box(c,0,0,w,header,bg);
    char buf[128], full[32]={0};
    lunar(day_number,full,sizeof(full));
    snprintf(buf,sizeof(buf),"%s %d",names[month],year);
    label(c,16,p?34:38,p?39:34,fg,buf,p?324:277,true);
    snprintf(buf,sizeof(buf),"星期%s   農曆 %s",week[t.tm_wday],full);
    label(c,p?16:308,p?85:38,p?27:25,fg,buf,p?332:300,true);
    snprintf(buf,sizeof(buf),"%d",today);
    label(c,p?410:662,p?57:38,p?94:64,fg,buf,p?122:94,false);

    int footer=cfg->title[0] ? (p?44:34) : 0;
    int usage_h=cfg->usage_enabled ? (p?116:82) : 0;
    int line=p?34:27, top=header+(p?51:36);
    int bottom=h-footer-usage_h-(n ? (n+1)/2*line+12 : 0)-6;
    float rh=(bottom-top)/(float)rows, cw=(w-4)/7.0f;
    int size=rh*.53f, small=rh*.34f;
    if (size>(p?44:36)) size=p?44:36;
    if (small>(p?25:21)) small=p?25:21;
    for (int i=0;i<7;++i)
        label(c,2.5f+(i+.5f)*cw,(header+top+1)/2,p?28:22,ink(i),week[i],cw,false);
    box(c,8,top-2,w-16,2,BLACK);
    if (n) box(c,10,bottom+3,w-20,3,RED);
    int k=0;
    for (int d=1;d<=count;++d) {
        int index=first+d-1, col=index%7;
        float x=2+(col+.5f)*cw, y=top+(index/7+.5f)*rh;
        bool current=d==today;
        bool is_agy_rst=(d==agy_reset_day);
        if (current) box(c,x-cw/2+2.5f,y-rh/2+2.5f,cw-4,rh-4,YELLOW);
        snprintf(buf,sizeof(buf),"%d",d);
        int day_col = is_agy_rst ? BLUE : events[d] ? RED : current ? BLACK : ink(col);
        label(c,x+.5f,y-small*.58f+.5f,size,day_col,buf,cw-6,false);
        label(c,x+.5f,y+size*.49f+.5f,small,BLACK,
              lunar(day_number+d-today,NULL,0),cw-6,false);
        if (is_agy_rst) {
            int mx = events[d] ? (int)(x-cw/2+4.5f) : (int)(x+cw/2-8.5f);
            box(c,mx,y-rh/2+5.5f,7,7,BLUE);
        }
        if (events[d]) {
            box(c,x+cw/2-8.5f,y-rh/2+5.5f,7,7,RED);
            snprintf(buf,sizeof(buf),"%d  %s",d,events[d]);
            label(c,12+(k%2)*w/2,bottom+10+k/2*line+(line+1)/2,p?23:20,RED,buf,
                  (n==1?w:w/2)-22,true);
            ++k;
        }
    }
    if (usage_h) {
        int uy = h - footer - usage_h;
        int half = w / 2;
        int pad = 12;
        int cw2 = half - pad - 10;
        int h_sz = p ? 17 : 14;
        int t_sz = p ? 15 : 13;
        int r_sz = p ? 13 : 11;
        int bar_h = p ? 10 : 7;
        int y_hdr = uy + (p ? 18 : 14);
        int y_r1 = uy + (p ? 42 : 32);
        int y_r2 = uy + (p ? 80 : 58);
        int bar_dy = p ? 12 : 9;

        box(c, 10, uy + 2, w - 20, 2, BLACK);
        box(c, half - 1, uy + 10, 2, usage_h - 16, BLACK);

        /* Left: GEMINI (Used) */
        label(c, pad, y_hdr, h_sz, BLUE, "GEMINI", cw2 - 52, true);
        label_right(c, pad + cw2, y_hdr, r_sz, BLACK, "USED", 52);

        snprintf(buf, sizeof(buf), "5h %u%%", (unsigned)cfg->gem_cur);
        label(c, pad, y_r1, t_sz, BLACK, buf, cw2 * 56 / 100, true);
        if (cfg->gem_cur_rst[0]) label_right(c, pad + cw2, y_r1, r_sz, BLUE, cfg->gem_cur_rst, cw2 * 48 / 100);
        draw_usage_bar(c, pad, y_r1 + bar_dy, cw2, bar_h, cfg->gem_cur,
                       cfg->gem_cur >= 80 ? RED : cfg->gem_cur >= 60 ? YELLOW : BLUE);

        snprintf(buf, sizeof(buf), "Wk %u%%", (unsigned)cfg->gem_wk);
        label(c, pad, y_r2, t_sz, BLACK, buf, cw2 * 56 / 100, true);
        if (cfg->gem_wk_rst[0]) label_right(c, pad + cw2, y_r2, r_sz, BLUE, cfg->gem_wk_rst, cw2 * 48 / 100);
        draw_usage_bar(c, pad, y_r2 + bar_dy, cw2, bar_h, cfg->gem_wk,
                       cfg->gem_wk >= 80 ? RED : cfg->gem_wk >= 60 ? YELLOW : BLUE);

        /* Right: AGY (Remaining) */
        int rx = half + 10;
        char rst_buf[24];
        label(c, rx, y_hdr, h_sz, BLACK, "AGY", cw2 - 52, true);
        label_right(c, rx + cw2, y_hdr, r_sz, BLACK, "LEFT", 52);

        snprintf(buf, sizeof(buf), "5h %u%%", (unsigned)cfg->agy_5h);
        label(c, rx, y_r1, t_sz, BLACK, buf, cw2 * 38 / 100, true);
        format_agy_countdown(now, cfg->agy_5h_ts, cfg->agy_5h_rst, rst_buf, sizeof(rst_buf));
        if (rst_buf[0]) label_right(c, rx + cw2, y_r1, r_sz, BLACK, rst_buf, cw2 * 64 / 100);
        draw_usage_bar(c, rx, y_r1 + bar_dy, cw2, bar_h, cfg->agy_5h,
                       cfg->agy_5h <= 15 ? RED : cfg->agy_5h <= 30 ? YELLOW : BLUE);

        snprintf(buf, sizeof(buf), "Wk %u%%", (unsigned)cfg->agy_wk);
        label(c, rx, y_r2, t_sz, BLACK, buf, cw2 * 38 / 100, true);
        format_agy_countdown(now, cfg->agy_wk_ts, cfg->agy_wk_rst, rst_buf, sizeof(rst_buf));
        if (rst_buf[0]) label_right(c, rx + cw2, y_r2, r_sz, BLUE, rst_buf, cw2 * 64 / 100);
        draw_usage_bar(c, rx, y_r2 + bar_dy, cw2, bar_h, cfg->agy_wk,
                       cfg->agy_wk <= 15 ? RED : cfg->agy_wk <= 30 ? YELLOW : BLUE);
    }
    if (footer) {
        int diff=cfg->target_day-day_number, days=diff<0?-diff:diff;
        if (cfg->target_day && diff)
            snprintf(buf,sizeof(buf),"%s - %d day%s %s",cfg->title,days,days==1?"":"s",diff>0?"left":"ago");
        else snprintf(buf,sizeof(buf),"%s%s",cfg->title,cfg->target_day?" - Today":"");
        box(c,12,h-footer+2,w-24,footer-10,YELLOW);
        label(c,w/2,h-footer/2-2,p?20:17,BLACK,buf,w-46,false);
    }
    return true;
}
