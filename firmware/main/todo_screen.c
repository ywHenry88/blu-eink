#include "todo_screen.h"
#include <stdio.h>
#include <string.h>

typedef struct {
    const char *chars;
    const uint8_t *widths, *bits;
    int w, h;
} font_t;
#include "status_fonts.h"

static void dot(uint8_t *raw, int x, int y, int color)
{
    if ((unsigned)x>=480 || (unsigned)y>=720) return;
    int bit=x*720+719-y;
    uint8_t mask=128>>(bit&7);
    if (color==2) raw[bit/8]^=mask;
    else if (color) raw[bit/8]|=mask;
    else raw[bit/8]&=~mask;
}

static void rect(uint8_t *raw,int x,int y,int w,int h,int color)
{
    for (int j=0;j<h;++j)
        for (int i=0;i<w;++i) dot(raw,x+i,y+j,color);
}

static void line(uint8_t *raw,int center,int y,const char *s,int color)
{
    int width=0;
    for (const char *p=s;*p;++p) {
        const char *g=strchr(value.chars,*p);
        if (g) width+=value.widths[g-value.chars];
    }
    int x=center-width/2;
    for (; *s; ++s) {
        const char *g=strchr(value.chars,*s);
        if (!g) continue;
        int idx=g-value.chars;
        const uint8_t *glyph=value.bits+idx*value.w*value.h/8;
        for (int j=0;j<value.h;++j)
            for (int i=0;i<value.w;++i) {
                int bit=j*value.w+i;
                if (glyph[bit/8] & (128>>(bit&7))) dot(raw,x+i,y+j,color);
            }
        x+=value.widths[idx];
    }
}

void todo_render(uint8_t *raw,unsigned count,unsigned done,int selected,bool pending,bool failed)
{
    unsigned completed=0;
    for (int i=0;i<count;++i) {
        int y=104+82*i;
        rect(raw,64,y+23,34,34,1);
        if (done & (1u<<i)) {
            completed++;
            for (int k=0;k<=23;++k)
                rect(raw,68+k,y+37+(k<=8?k:16-k),5,5,0);
        } else rect(raw,68,y+27,26,26,0);
        if (i==selected) rect(raw,8,y,464,80,2);
    }
    char progress[24];
    rect(raw,314,0,166,92,1);
    rect(raw,0,600,480,120,0);
    if (selected>=0) {
        rect(raw,0,0,314,92,1);
        line(raw,152,31,"Select task",0);
        snprintf(progress,sizeof(progress),"%d of %u",selected+1,count);
        line(raw,240,614,(done&(1u<<selected))?"Tap next   Hold 1s to reopen":"Tap next   Hold 1s to tick",1);
        line(raw,240,659,"Wait 20s to cancel",1);
    } else {
        snprintf(progress,sizeof(progress),"%u of %u done",completed,count);
        line(raw,240,614,failed?"Save failed - retry":pending?"Saved - sync pending":"Tap SW1 to refresh",1);
        line(raw,240,659,"Hold 1s to edit",1);
    }
    line(raw,397,31,progress,0);
}
