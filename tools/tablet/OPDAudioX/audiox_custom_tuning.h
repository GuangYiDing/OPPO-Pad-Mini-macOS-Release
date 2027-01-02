// SPDX-License-Identifier: BSD-2-Clause-Patent
// Versioned user tuning protocol; coefficients are prepared on a non-RT thread.
#ifndef OPD_AUDIOX_CUSTOM_TUNING_H
#define OPD_AUDIOX_CUSTOM_TUNING_H
#include "audiox_tuning.h"
#include <errno.h>
#include <fcntl.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#ifndef AUDIOX_TUNING_CONFIG
#define AUDIOX_TUNING_CONFIG "/Library/Application Support/OPDAudioX/tuning.conf"
#endif
#define AUDIOX_CONFIG_BYTES 512
#define AUDIOX_FADE_FRAMES 1920u // 40 ms

typedef struct {
    AudioxTuning profile;
    int responsive;
    double gains[PEQ_N];
} AudioxTuningConfig;

static inline const char *audiox_profile_name(AudioxTuning p) {
    return p==AUDIOX_TUNING_WARM ? "warm" : p==AUDIOX_TUNING_CUSTOM ? "custom" : p==AUDIOX_TUNING_NATIVE ? "native" : "stock";
}
static inline AudioxTuningConfig audiox_config_default(AudioxTuning profile) {
    AudioxTuningConfig c={0};
    static const double measured[PEQ_N]={0,0,0,0,0,0,0,-10,-6,-3};
    c.profile=profile==AUDIOX_TUNING_WARM ? AUDIOX_TUNING_NATIVE : profile;
    c.responsive=1;
    if (profile==AUDIOX_TUNING_NATIVE) memcpy(c.gains,measured,sizeof(c.gains));
    if (profile==AUDIOX_TUNING_WARM) memcpy(c.gains,eq_db,sizeof(c.gains));
    return c;
}
static inline int audiox_config_equal(const AudioxTuningConfig *a,const AudioxTuningConfig *b) {
    return a->profile==b->profile && a->responsive==b->responsive &&
        memcmp(a->gains,b->gains,sizeof(a->gains))==0;
}
// Exactly one versioned record. Refuse trailing fields, nonfinite numbers,
// missing bands and unknown versions. No path or executable is configurable.
static inline int audiox_config_parse(const char *text, AudioxTuningConfig *out) {
    if (!text || strlen(text)>=AUDIOX_CONFIG_BYTES) return -1;
    char buf[AUDIOX_CONFIG_BYTES]; strcpy(buf,text);
    char *save=NULL,*version=strtok_r(buf," \t\r\n",&save);
    char *profile=strtok_r(NULL," \t\r\n",&save),*curve=strtok_r(NULL," \t\r\n",&save);
    if (!version || strcmp(version,"1") || !profile || !curve) return -1;
    AudioxTuningConfig c={0};
    if (!strcmp(profile,"stock")) c.profile=AUDIOX_TUNING_STOCK;
    else if (!strcmp(profile,"warm")) c.profile=AUDIOX_TUNING_WARM;
    else if (!strcmp(profile,"custom")) c.profile=AUDIOX_TUNING_CUSTOM;
    else if (!strcmp(profile,"native")) c.profile=AUDIOX_TUNING_NATIVE;
    else return -1;
    // Keep reading both v1 tokens. Never change the volume policy on preset switch.
    if (strcmp(curve,"responsive") && strcmp(curve,"stock")) return -1;
    c.responsive=1;
    if (c.profile==AUDIOX_TUNING_CUSTOM || c.profile==AUDIOX_TUNING_NATIVE) {
        for(unsigned i=0;i<PEQ_N;i++) {
            char *s=strtok_r(NULL," \t\r\n",&save),*end=NULL;
            if(!s) return -1;
            errno=0; double v=strtod(s,&end);
            if(errno || end==s || *end || !isfinite(v) || v< -12 || v>12) return -1;
            c.gains[i]=v==0?0:v;
        }
    } else if(c.profile==AUDIOX_TUNING_WARM) c=audiox_config_default(c.profile);
    if(strtok_r(NULL," \t\r\n",&save)) return -1;
    *out=c; return 0;
}
static inline int audiox_config_format(const AudioxTuningConfig *c,char *buf,size_t size) {
    if(c->profile<AUDIOX_TUNING_STOCK || c->profile>AUDIOX_TUNING_NATIVE ||
       (c->responsive!=0 && c->responsive!=1))return -1;
    int n=snprintf(buf,size,"1 %s %s",audiox_profile_name(c->profile),c->responsive?"responsive":"stock");
    if(n<0 || (size_t)n>=size) return -1;
    size_t used=(size_t)n;
    if(c->profile==AUDIOX_TUNING_CUSTOM || c->profile==AUDIOX_TUNING_NATIVE) for(unsigned i=0;i<PEQ_N;i++) {
        n=snprintf(buf+used,size-used," %.6g",c->gains[i]);
        if(n<0 || (size_t)n>=size-used) return -1;
        used+=(size_t)n;
    }
    if(used+2>size) return -1;
    buf[used++]='\n';buf[used]='\0';return (int)used;
}
static inline int audiox_config_prepare(const AudioxTuningConfig *c,PersonalEq *eq) {
    memset(eq,0,sizeof(*eq));
    if(c->profile==AUDIOX_TUNING_STOCK) return 0;
    if(c->profile==AUDIOX_TUNING_NATIVE) {
        for(unsigned i=0;i<PEQ_N;i++)
            if(!isfinite(c->gains[i]) || c->gains[i]<-12 || c->gains[i]>12) return -1;
        double boost=0;
        for(unsigned i=0;i<PEQ_N;i++) boost=fmax(boost,c->gains[i]);
        eq->preamp=pow(10.0,-boost/20.0);
        return 0;
    }
    if(c->profile==AUDIOX_TUNING_WARM) return peq_init(eq);
    if(c->profile==AUDIOX_TUNING_CUSTOM) return peq_init_targets(eq,c->gains,1);
    return -1;
}
// Root owns the directory and the pre-created file; ordinary GUI clients can
// read/write the file (staff group) but cannot replace it. No root-side write.
static inline int audiox_config_open(const char *path,int flags,int lock) {
    int fd=open(path,flags|O_NOFOLLOW|O_NONBLOCK|O_CLOEXEC);
    if(fd<0) return -1;
    struct stat st;
    if(fstat(fd,&st)!=0 || !S_ISREG(st.st_mode) || st.st_nlink!=1 || flock(fd,lock|LOCK_NB)!=0) {
        close(fd); return -1;
    }
    return fd;
}
static inline int audiox_config_read_revision(const char *path,AudioxTuningConfig *c,struct timespec *revision) {
    int fd=audiox_config_open(path,O_RDONLY,LOCK_SH);if(fd<0)return -1;
    if(revision) {
        struct stat st;
        if(fstat(fd,&st)!=0){close(fd);return -1;}
#ifdef __APPLE__
        *revision=st.st_mtimespec;
#else
        *revision=st.st_mtim;
#endif
    }
    char buf[AUDIOX_CONFIG_BYTES];ssize_t n=read(fd,buf,sizeof(buf));close(fd);
    if(n<=0 || n>=(ssize_t)sizeof(buf) || memchr(buf,'\0',(size_t)n))return -1;
    buf[n]='\0';return audiox_config_parse(buf,c);
}
static inline int audiox_config_read(const char *path,AudioxTuningConfig *c) {
    return audiox_config_read_revision(path,c,NULL);
}
static inline int audiox_same_revision(struct timespec a,struct timespec b) {
    return a.tv_sec==b.tv_sec && a.tv_nsec==b.tv_nsec;
}
// Keep the current vendor endpoint intact while blending into the local EQ.
// Returning to stock must explicitly clear any GEQ still held by the engine.
static inline int audiox_update_vendor(AudioxTuning next) {
    return next==AUDIOX_TUNING_NATIVE || next==AUDIOX_TUNING_STOCK;
}
static inline int audiox_store_record(int fd,const char *buf,ssize_t length) {
    ssize_t done=0;
    while(done<length) {
        ssize_t count=pwrite(fd,buf+done,length-done,done);
        if(count<0 && errno==EINTR)continue;
        if(count<=0)return -1;
        done+=count;
    }
    return ftruncate(fd,length)==0 && fsync(fd)==0 ? 0 : -1;
}
static inline int audiox_config_write(const char *path,const AudioxTuningConfig *c) {
    char buf[AUDIOX_CONFIG_BYTES];int n=audiox_config_format(c,buf,sizeof(buf));
    if(n<0)return -1;
    AudioxTuningConfig check;PersonalEq eq;
    if(audiox_config_parse(buf,&check)!=0 || audiox_config_prepare(&check,&eq)!=0)return -1;
    int fd=audiox_config_open(path,O_RDWR,LOCK_EX);if(fd<0)return -1;
    char previous[AUDIOX_CONFIG_BYTES];
    ssize_t size=pread(fd,previous,sizeof(previous),0);
    if(size<0 || size>=(ssize_t)sizeof(previous)) { close(fd); return -1; }
    int rc=audiox_store_record(fd,buf,n);
    if(rc && audiox_store_record(fd,previous,size))
        fprintf(stderr,"AudioX: failed to restore the previous tuning record\n");
    if(close(fd)!=0)rc=-1;
    return rc;
}

// One producer (main loop), one consumer (render callback). Slot ownership:
// a false flag belongs to producer; true belongs to consumer. Both acquire
// before touching and release after copying, no RT locking or allocation.
typedef struct {
    _Atomic int ready;
    AudioxTuning profile;
    PersonalEq eq;
} AudioxEqMailbox;
static inline void audiox_mailbox_init(AudioxEqMailbox *m){atomic_init(&m->ready,0);}
static inline int audiox_mailbox_publish(AudioxEqMailbox *m,AudioxTuning profile,const PersonalEq *eq) {
    if(atomic_load_explicit(&m->ready,memory_order_acquire))return 0;
    m->profile=profile;m->eq=*eq;
    atomic_store_explicit(&m->ready,1,memory_order_release);return 1;
}
static inline int audiox_mailbox_take(AudioxEqMailbox *m,AudioxTuning *profile,PersonalEq *eq) {
    if(!atomic_load_explicit(&m->ready,memory_order_acquire))return 0;
    *profile=m->profile;*eq=m->eq;
    atomic_store_explicit(&m->ready,0,memory_order_release);return 1;
}
typedef struct {
    AudioxTuning profile,next_profile;
    PersonalEq eq,next;
    unsigned fade_pos;
    int fading;
} AudioxLiveEq;
static inline void audiox_live_eq_init(AudioxLiveEq *r,AudioxTuning profile,const PersonalEq *eq) {
    memset(r,0,sizeof(*r));r->profile=profile;r->eq=*eq;
}
static inline void audiox_live_eq_accept(AudioxLiveEq *r,AudioxEqMailbox *m,int immediate) {
    if(r->fading && !immediate)return;
    AudioxTuning p;PersonalEq eq;
    if(!audiox_mailbox_take(m,&p,&eq))return;
    if(immediate)audiox_live_eq_init(r,p,&eq);
    else {r->next_profile=p;r->next=eq;r->fade_pos=0;r->fading=1;}
}
static inline void audiox_live_eq_reset(AudioxLiveEq *r) {
    if(r->fading){r->profile=r->next_profile;r->eq=r->next;r->fading=0;}
    peq_reset(&r->eq);r->fade_pos=0;
}
// Called by the render thread both before filling the FIFO and before
// copying to the device. Native GEQ shares the vendor (stock) endpoint.
static inline void audiox_sync_stream(AudioxLiveEq *live,AudioxEqMailbox *mailbox,
        uint32_t *epoch,uint32_t observed,uint64_t position,int drift,
        uint64_t *rd,uint32_t *input,uint32_t *out_rd,uint32_t *out_wr) {
    if(!drift && *epoch==observed)return;
    audiox_live_eq_reset(live);
    audiox_reset_warm_stream(&live->eq,rd,input,out_rd,out_wr,position);
    audiox_live_eq_accept(live,mailbox,1);
    *epoch=observed;
}
static inline int audiox_live_eq_needs_stock(const AudioxLiveEq *r) {
    return r->profile==AUDIOX_TUNING_STOCK || (r->fading && r->next_profile==AUDIOX_TUNING_STOCK);
}
// stock points to the already-rendered vendor DSP output (or transparent
// fallback). Crossfade uses preallocated states, no solver on RT. Bypass is
// handled outside this function and remains an exact copy.
static inline void audiox_live_eq_render(AudioxLiveEq *r,const float *in,const float *stock,float *out,size_t frames) {
    // A failed vendor block supplies dry audio only at the stock endpoint.
    if(!stock) stock=in;
    if(!r->fading) {
        if(r->profile==AUDIOX_TUNING_STOCK)memcpy(out,stock,frames*2*sizeof(float));
        else peq_block(&r->eq,in,out,frames);
        return;
    }
    for(size_t i=0;i<frames;i++) {
        double t=fmin(1.0,(double)(r->fade_pos+1)/AUDIOX_FADE_FRAMES);
        for(unsigned ch=0;ch<2;ch++){
            size_t j=i*2+ch;
            double a=r->profile==AUDIOX_TUNING_STOCK?stock[j]:peq_sample(&r->eq,ch,in[j]);
            double b=r->next_profile==AUDIOX_TUNING_STOCK?stock[j]:peq_sample(&r->next,ch,in[j]);
            double v=a+(b-a)*t;out[j]=(float)(isfinite(v)?fmax(-1,fmin(1,v)):0);
        }
        if(r->fade_pos<AUDIOX_FADE_FRAMES)r->fade_pos++;
    }
    if(r->fade_pos>=AUDIOX_FADE_FRAMES){r->profile=r->next_profile;r->eq=r->next;r->fading=0;}
}
#endif
