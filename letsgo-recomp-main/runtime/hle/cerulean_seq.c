/* Public interface (stdlib.h supplies size_t):
 * typedef struct { const uint8_t *data; size_t size; } CerSeqFile;
 * int cerulean_seq_count(void);
 * const char *cerulean_seq_name(int index);
 * bool cerulean_seq_compose(int index, CerSeqFile ee410, CerSeqFile ee420,
 *                          CerSeqFile ee620, uint8_t **out, size_t *size);
 * Success transfers a malloc'd buffer to the caller; failure clears outputs.
 * Inputs are borrowed and must remain valid throughout the call.
 */
#include <stdint.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <math.h>
/* Keep Python's separately rounded double operations on FMA-capable hosts. */
#pragma STDC FP_CONTRACT OFF

typedef struct { const uint8_t *data; size_t size; } CerSeqFile;
#define WILD 4
#define THROW_END 16
#define ABSORB 40
#define FALL 86
#define FAIL 74
#define SUCCESS 120
#define CAMLEN 40
#define PARK (-2000.0)
#define SOUND_ROW 20
#define FLYLEN 30
#define ARC 50.0
#define ARC_AXIS 1
#define ARC_STEPS 30
#define ARC_EASE_UP 3
#define ARC_EASE_DOWN 5
#define ARC_TOP 0.55
#define GONE 70
#define TAIL 420
#define HOVER 59.0
static const double FLY[] = {300,40,0}, SPIN[] = {0,0,-720};
static const int SHAKES[] = {65,71,79}, SLOTS[] = {2,3,4,5,6,12,30};
static const int FAINT_SHRINK[] = {60,88}, PTCL_ROWS[] = {8,9,10};
static const double PTCL_SCALE[] = {0.8,1.2};
/* ARC_EASE and ARC_TOP are only used by the disabled ARC_STEPS=0 branch. */
#define ARC_EASE {ARC_EASE_UP, ARC_EASE_DOWN}
static const char *const SHAKE_SOUNDS[] = {"Play_SE_hokaku_sys_005_ball_spin", "Play_SE_hokaku_sys_028_ball_shake", "Play_SE_hokaku_sys_029_ball_shake"};
static const char STAR[] = "data:/bin/battle/waza/particle/ee003/ee003_star.ptcl";
static const unsigned PAYLOAD_TABLE[] = {
0x0,0x0,0x2c,0x3c,0x40,0x8,0x4,0x18,0x1c,0x14,0x24,0xc,0x8,0x4,0x4,0x8,0x8,0x48,0x48,0x8,0x8,0x8,0x4,0x8,0x24,0x8,0x4c,0x4,0x1c,0x4,0xc,0x4,0x14,0xc,0x0,0x3c,0x54,0x2c,0x4,0x14,0x14,0x8,0x18,0x14,0x224,0x210,0x248,0x34,0x218,0x4,0x4,0xc,0x4,0x0,0x114,0x0,0x0,0x20,0x3c,0x1c,0x28,0x3c,0x14,0x14,0x14,0x30,0x14,0x1c,0x48,0x20,0x4c,0x4,0x10,0x18,0x0,0x14,0x0,0x110,0x10,0x0,0x20,0x3c,0x1c,0x3c,0x14,0x14,0x14,0x30,0x14,0x1c,0x4,0x48,0x20,0x54,0x2c,0x4,0x10,0x34,0x18,0x4c,0x44,0x44,0x108,0x100,0x4,0x8,0x40,0x28,0x2c,0x0,0x14,0x0,0x44,0x84,0x40,0x40,0xc,0x14,0x1c,0x18,0x18,0x14,0x10,0x0,0xc,0x4,0x4,0x4,0x8,0x0,0x14,0x10,0x8,0x4,0x18,0xc,0x18,0xc,0xc,0x14,0x10,0x0,0x50,0x48,0x10,0x2c,0x18,0x10,0x10,0x10,0x18,0x18,0x18,0x1c,0x18,0x50,0x50,0x14,0x4,0xc,0x0,0x18,0x40,0x8,0x4,0x18,0x8,0x4,0x4,0x8,0x44,0xc,0xc,0x8,0x8,0x8,0x0,0x0,0x10,0xc,0x0,0x4,0x0,0x4,0x8,0x8,0x8,0x8,0x30,0x4,0x8,0x4,0x4,0x4,0x4,0x4,0x4,0x0,0x8,0x8,0x8,0x0,0x8,0x1c,0x8,0x0,0x14,0x0,0x1c,0x8,0x8,0x8,0x8,0x4,0x8,0x18,0x18,0x4,0x10,0x18,0x18,0x14,0x14,0x10,0x10,0x4,0x8
};
typedef struct {
    uint32_t start, end;
    uint16_t tindex, tside, pad, op;
    uint8_t payload[0x248];
} Record;
typedef struct { Record *r; size_t n, cap; const uint8_t *header, *tail; size_t tail_size; } Sequence;
static uint16_t u16(const uint8_t *p) { return (uint16_t)(p[0] | (uint16_t)p[1]<<8); }
static uint32_t u32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1]<<8 | (uint32_t)p[2]<<16 | (uint32_t)p[3]<<24; }
static void w16(uint8_t *p, uint16_t v) { p[0]=(uint8_t)v; p[1]=(uint8_t)(v>>8); }
static void w32(uint8_t *p, uint32_t v) { p[0]=(uint8_t)v; p[1]=(uint8_t)(v>>8); p[2]=(uint8_t)(v>>16); p[3]=(uint8_t)(v>>24); }
static void wi(Record *r, unsigned i, uint32_t v) { w32(r->payload+4*i,v); }
static void wf(Record *r, unsigned i, double v) { float f=(float)v; uint32_t b; memcpy(&b,&f,4); wi(r,i,b); }
static bool append(Sequence *s, Record r) {
    if(s->n==s->cap) {
        size_t c=s->cap ? s->cap*2 : 64; Record *p;
        if(c<s->cap || c>SIZE_MAX/sizeof(*p)) return false;
        p=(Record *)realloc(s->r,c*sizeof(*p)); if(!p) return false;
        s->r=p; s->cap=c;
    }
    s->r[s->n++]=r; return true;
}
static bool read_seq(CerSeqFile f, Sequence *s) {
    size_t o=16;
    if(!f.data || f.size<20 || memcmp(f.data,"SESD",4)) return false;
    s->header=f.data;
    for(;;) {
        Record r; unsigned n;
        if(f.size-o<4) return false;
        if(u32(f.data+o)==UINT32_MAX) { s->tail=f.data+o; s->tail_size=f.size-o; return true; }
        if(f.size-o<16) return false;
        memset(&r,0,sizeof(r));
        r.start=u32(f.data+o); r.end=u32(f.data+o+4);
        r.tindex=u16(f.data+o+8); r.tside=u16(f.data+o+10);
        r.pad=u16(f.data+o+12); r.op=u16(f.data+o+14);
        if(r.op>=sizeof(PAYLOAD_TABLE)/sizeof(*PAYLOAD_TABLE)) return false;
        n=PAYLOAD_TABLE[r.op]; o+=16;
        if(n>f.size-o) return false;
        memcpy(r.payload,f.data+o,n); o+=n;
        if(!append(s,r)) return false;
    }
}
/* Same printable-run scan as Record.strings(), including suffix candidates. */
static bool string_at(const Record *r, const char *text, bool substring, size_t *off) {
    size_t i=0,n=PAYLOAD_TABLE[r->op], len=text?strlen(text):0;
    while(i<n) {
        size_t j=i,k;
        while(j<n && r->payload[j]>=0x20 && r->payload[j]<0x7f) ++j;
        if(j-i>=3 && (j==n || r->payload[j]==0)) {
            if(!text || (!substring && j-i==len && !memcmp(r->payload+i,text,len))) { if(off) *off=i; return true; }
            if(substring && len<=j-i) for(k=i;k<=j-len;++k) if(!memcmp(r->payload+k,text,len)) return true;
            i=j;
        } else ++i;
    }
    return false;
}
static bool find(const Sequence *s, unsigned op, int start, int ti, const char *text, unsigned nth, Record *out) {
    size_t i;
    for(i=0;i<s->n;++i) { const Record *r=&s->r[i];
        if(r->op==op && (start<0 || r->start==(unsigned)start) && (ti<0 || r->tindex==ti) && (!text || string_at(r,text,false,NULL))) {
            if(!nth) { *out=*r; return true; } --nth;
        }
    }
    return false;
}
static Record at(Record r,uint32_t start,uint32_t end,int ti) { r.start=start; r.end=end; if(ti>=0) r.tindex=(uint16_t)ti; return r; }
static bool named(Record *r,const char *name) {
    size_t off,n=strlen(name), field=(r->op==0x6a || r->op==0x70 || r->op==0xaa)?0x40:0x100;
    if(!string_at(r,NULL,false,&off) || field>PAYLOAD_TABLE[r->op]-off) return false;
    memset(r->payload+off,0,field); memcpy(r->payload+off,name,n<field?n:field); return true;
}
static Record put(Record PLACE,double height,uint32_t frame,int slot) { Record r=at(PLACE,frame,frame,slot); wf(&r,3,height); return r; }
static bool burst(Sequence *out,const Sequence *src,Record PLACE,uint32_t frame,double height,int row,const char *path,bool stars,int length) {
    size_t i,k=0;
    for(i=0;i<src->n;++i) {
        Record r=src->r[i];
        if(r.start!=170 || r.tindex!=0 || !(r.op==0x36 || r.op==0x3a || r.op==0x3e || r.op==0)) continue;
        if(r.end<170 || (r.end!=228 && r.end-170>UINT32_MAX-frame)) return false;
        r=at(r,frame,frame+(r.end==228?(uint32_t)length:r.end-170),row);
        if(r.op==0x36 && path && !named(&r,path)) return false;
        if(r.op==0x3a) { memcpy(r.payload,PLACE.payload,PAYLOAD_TABLE[0x51]); wf(&r,3,height); }
        if(r.op==0x3e) { double v; if(k>=2) return false; v=stars?0.8:PTCL_SCALE[k]; ++k; wf(&r,0,v); wf(&r,1,v); wf(&r,2,v); }
        if(!append(out,r)) return false;
    }
    return true;
}
static int priority(unsigned op) { return op==0x4e?0:op==0x51?1:2; }
static void sort_records(Sequence *s) {
    size_t i,j;
    for(i=1;i<s->n;++i) { Record r=s->r[i]; j=i;
        while(j && (s->r[j-1].start>r.start || (s->r[j-1].start==r.start && priority(s->r[j-1].op)>priority(r.op)))) { s->r[j]=s->r[j-1]; --j; }
        s->r[j]=r;
    }
}
static bool write_seq(const Sequence *s,uint32_t frames,uint8_t **out,size_t *size) {
    size_t total=16,i,o=16; uint8_t *p;
    for(i=0;i<s->n;++i) { size_t n=16+PAYLOAD_TABLE[s->r[i].op]; if(n>SIZE_MAX-total) return false; total+=n; }
    if(s->tail_size>SIZE_MAX-total) return false;
    total+=s->tail_size; p=(uint8_t *)malloc(total); if(!p) return false;
    memcpy(p,s->header,16); w32(p+12,frames);
    for(i=0;i<s->n;++i) { const Record *r=&s->r[i]; size_t n=PAYLOAD_TABLE[r->op];
        w32(p+o,r->start); w32(p+o+4,r->end); w16(p+o+8,r->tindex); w16(p+o+10,r->tside); w16(p+o+12,r->pad); w16(p+o+14,r->op);
        memcpy(p+o+16,r->payload,n); o+=16+n;
    }
    memcpy(p+o,s->tail,s->tail_size); *out=p; *size=total; return true;
}
int cerulean_seq_count(void) { return 6; }
const char *cerulean_seq_name(int index) {
    static const char *const names[]={"cr_throw_0","cr_throw_1","cr_throw_2","cr_throw_3","cr_catch","cr_faint"};
    return index>=0 && index<6?names[index]:NULL;
}
bool cerulean_seq_compose(int index,CerSeqFile ee410,CerSeqFile ee420,CerSeqFile ee620,uint8_t **out,size_t *size) {
    Sequence a={0},b={0},c={0},s={0};
    Record ANIM,SPAWN,PLACE,SOUND,SHOW,SCALE0,SCALE1,SPAN,MOVE,CAM,r;
    struct { uint32_t start; const char *name; double height; } motions[7];
    size_t i,j,nm=0,original; unsigned k,shakes; uint32_t t,gone=0,frames,soundrow=SOUND_ROW;
    double done[3]={0,0,0},h0=0; bool ok=false,caught=index==4;
    if(out) *out=NULL;
    if(size) *size=0;
    if(!out || !size || index<0 || index>=6 || sizeof(float)!=4) return false;
    if(!read_seq(ee410,&a) || !read_seq(ee420,&b) || !read_seq(ee620,&c)) goto cleanup;
#define ADD(x) do { if(!append(&s,(x))) goto cleanup; } while(0)
#define FIND(dst,src,op,st,ti,txt,nth) do { if(!find(&(src),op,st,ti,txt,nth,&(dst))) goto cleanup; } while(0)
#define SOUND_AT(name,frame) do { r=at(SOUND,frame,frame,-1); if(!named(&r,name)) goto cleanup; ADD(r); } while(0)
#define MOTION(frame,label,y) do { motions[nm].start=frame; motions[nm].name=label; motions[nm++].height=y; } while(0)
    s.header=index==5?c.header:b.header; s.tail=index==5?c.tail:b.tail; s.tail_size=index==5?c.tail_size:b.tail_size;
    if(index==5) {
        for(i=0;i<c.n;++i) { r=c.r[i];
            if(r.op==0x36 || r.op==0x3d || r.op==0x40 || r.op==0x3e || r.op==0x3a || r.op==0x43) continue;
            if(r.op==0x70 && string_at(&r,"poke_ball",true,NULL)) continue;
            if(r.op==0 && (r.start==79 || r.start==96)) continue;
            if(r.op==7 && r.start==80) { r.start=FAINT_SHRINK[0]; r.end=FAINT_SHRINK[1]; }
            if(r.start>=149) { if(r.end<40) goto cleanup; r.start-=40; r.end-=40; } ADD(r);
        }
        frames=110; goto serialize;
    }
    FIND(ANIM,a,0x6a,-1,-1,"to_ee400_ball",0);
    FIND(SPAWN,a,0x4e,-1,2,NULL,0); FIND(PLACE,a,0x51,-1,2,NULL,0);
    FIND(SOUND,b,0x70,-1,-1,"Play_SE_battle_sys_018_ball_throw",0);
    FIND(SHOW,a,0x0c,175,-1,NULL,0); FIND(SCALE0,a,7,175,-1,NULL,0); FIND(SCALE1,a,7,175,-1,NULL,1);
    FIND(SPAN,a,0,112,2,NULL,0); FIND(MOVE,a,0x50,-1,-1,NULL,0); FIND(CAM,a,0x24,-1,-1,NULL,0);
    ADD(at(SOUND,0,0,-1)); r=at(CAM,2,2+CAMLEN,-1); r.tside=0; ADD(r);
    t=THROW_END; r=at(MOVE,t,t,2); for(j=0;j<3;++j) wf(&r,(unsigned)j,-FLY[j]); ADD(r);
    /* ew006's first 0x55 has pad=0; all five payload words and all
       other header fields are overwritten by the default Python path. */
    memset(&r,0,sizeof(r)); r.op=0x55; r=at(r,t+1,t+FLYLEN,2);
    for(j=0;j<3;++j) wf(&r,(unsigned)j,SPIN[j]);
    wi(&r,3,1); wi(&r,4,0); ADD(r);
    for(k=1;k<=ARC_STEPS;++k) {
        /* FLYLEN == ARC_STEPS, so Python round(FLYLEN*k/n) is exactly k. */
        double share=(double)k/FLYLEN, h=4*ARC*share*(1-share),step[3];
        for(j=0;j<3;++j) { step[j]=(k<ARC_STEPS?FLY[j]*share:FLY[j])-done[j]; done[j]+=step[j]; }
        step[ARC_AXIS]+=h-h0; h0=h; r=at(MOVE,t+k,t+k,2);
        for(j=0;j<3;++j) wf(&r,(unsigned)j,step[j]);
        ADD(r);
    }
    t+=FLYLEN+2; MOTION(t,"to_capture01_absorb",HOVER);
    if(!burst(&s,&a,PLACE,t+2,HOVER,PTCL_ROWS[0],NULL,false,58)) goto cleanup;
    SOUND_AT("Play_SE_hokaku_sys_003_absorption",t);
    r=at(SCALE1,t,t+24,-1); wi(&r,0,WILD); for(j=1;j<=3;++j) wf(&r,(unsigned)j,0.01); wi(&r,4,0); wi(&r,5,4); ADD(r);
    r=at(SHOW,t+26,t+26,-1); wi(&r,0,WILD); wi(&r,1,0); ADD(r);
    MOTION(t+28,"to_capture01_close",HOVER); t+=ABSORB;
    MOTION(t,"to_capture01_fall",0); SOUND_AT("Play_SE_battle_sys_001_ball_drop",t+40); t+=FALL;
    shakes=caught?3:(unsigned)index;
    for(k=0;k<shakes;++k) {
        static const char *const names[]={"to_capture01_yure01","to_capture01_yure02","to_capture01_yure03"};
        MOTION(t,names[k],0); SOUND_AT(SHAKE_SOUNDS[k],t+8); t+=SHAKES[k];
    }
    if(caught) {
        MOTION(t,"to_capture01_success",0); SOUND_AT("Play_SE_hokaku_sys_008_ball_close",t+4);
        if(!burst(&s,&a,PLACE,t+4,10,PTCL_ROWS[2],STAR,true,68)) goto cleanup;
        t+=SUCCESS+TAIL; gone=t-GONE;
        if(!burst(&s,&a,PLACE,gone,10,PTCL_ROWS[1],STAR,true,58)) goto cleanup;
    } else {
        MOTION(t,"to_capture01_failure",0); SOUND_AT("Play_SE_hokaku_sys_006_ball_open",t+4);
        if(!burst(&s,&a,PLACE,t+6,0,PTCL_ROWS[1],NULL,false,58)) goto cleanup;
        for(i=0;i<a.n;++i) { r=a.r[i];
            if(r.start==170 && r.tindex==0 && (r.op==0x36 || r.op==0x3a || r.op==0x44 || r.op==0x3e || r.op==0)) {
                if(r.end<r.start || r.end-r.start>UINT32_MAX-t-8) goto cleanup;
                ADD(at(r,t+8,t+8+r.end-r.start,-1));
            }
        }
        r=at(SHOW,t+12,t+12,-1); wi(&r,0,WILD); wi(&r,1,1); ADD(r);
        r=at(SCALE0,t+12,t+12,-1); wi(&r,0,WILD); ADD(r);
        r=at(SCALE1,t+12,t+42,-1); wi(&r,0,WILD); ADD(r); t+=FAIL;
    }
    for(i=0;i<nm;++i) {
        uint32_t start=motions[i].start,end=i+1<nm?motions[i+1].start:t,show=i?start:THROW_END; int slot=SLOTS[i];
        ADD(at(SPAWN,0,t,slot)); ADD(put(PLACE,PARK,0,slot)); ADD(at(SPAN,0,t,slot)); ADD(put(PLACE,motions[i].height,show,slot));
        if(i+1<nm) ADD(put(PLACE,PARK,end,slot)); else if(caught) ADD(put(PLACE,PARK,gone+4,slot));
        r=at(ANIM,start,start,slot); if(!named(&r,motions[i].name)) goto cleanup; ADD(r);
    }
    original=s.n;
    for(i=0;i<original;++i) { r=s.r[i]; if((r.op==0x0c || r.op==7) && r.tside==0x6e) { r.tside=0x6f; ADD(r); } }
    for(i=0;i<s.n;++i) if(s.r[i].op==0x70) { if(soundrow>UINT16_MAX) goto cleanup; s.r[i].tindex=(uint16_t)soundrow++; }
    sort_records(&s); frames=t+4; for(i=0;i<s.n;++i) if(s.r[i].end>frames) frames=s.r[i].end;
serialize:
    ok=write_seq(&s,frames,out,size);
cleanup:
    free(a.r); free(b.r); free(c.r); free(s.r); return ok;
#undef ADD
#undef FIND
#undef SOUND_AT
#undef MOTION
}
