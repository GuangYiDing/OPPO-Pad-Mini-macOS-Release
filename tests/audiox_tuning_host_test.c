// SPDX-License-Identifier: BSD-2-Clause-Patent
#define _POSIX_C_SOURCE 200809L
#if defined(__APPLE__)
#define _DARWIN_C_SOURCE
#else
#define _DEFAULT_SOURCE
#endif
#include <unistd.h>
static int fail_sync;
static int test_sync(int fd) {
    if (fail_sync) { fail_sync=0; return -1; }
    return fsync(fd);
}
#define fsync test_sync
#include "audiox_custom_tuning.h"
#undef fsync
#include <pthread.h>
#include <sched.h>
#include <assert.h>
#include <stdio.h>

typedef struct { int policy; unsigned calls; } MockConversion;
static int mock_db(void *opaque,float db,float *scalar) {
    MockConversion *m=opaque;
    m->calls++;
    if(m->policy==1 && db< -30) return -1; // device accepts only a subrange
    if(m->policy==2 && db> -20) { *scalar=0.01f; return 0; } // nonmonotonic
    if(m->policy==3 && m->calls==8) return -1; // intermittent failure
    *scalar=(db+40)/40;
    return 0;
}
static void test_map(void) {
    AudioxVolumeMap map;
    for(int policy=0;policy<=3;policy++) {
        MockConversion mock={policy,0};
        audiox_volume_map_init(&map,AUDIOX_TUNING_WARM,mock_db,&mock);
        assert(map.warm==(policy==0));
        float last=0;
        unsigned calls=mock.calls;
        for(int i=0;i<=1000;i++){
            float ui=i/1000.0f,v=audiox_volume_map_scalar(&map,ui);
            assert(v>=last && v>=0 && v<=1);
            if(policy!=0) assert(v==ui);
            last=v;
        }
        assert(mock.calls==calls && last==1);
    }
    MockConversion m={0,0};
    audiox_volume_map_init(&map,AUDIOX_TUNING_STOCK,mock_db,&m);
    assert(!map.warm && m.calls==0);
    assert(audiox_volume_map_scalar(&map,NAN)==0);
    assert(audiox_volume_map_scalar(&map,-1)==0 && audiox_volume_map_scalar(&map,2)==1);
}
static void test_start_prefill(void) {
    // At 48 kHz, the daemon's 20 ms prefill is 960 frames. These expected
    // cursor values are independent of the implementation under test.
    static const struct { uint64_t write, expected; } cases[] = {
        {0,0}, {479,0}, {959,0}, {960,0}, {961,1}, {1500,540},
        {UINT64_MAX,UINT64_MAX-960}
    };
    for (int profile=AUDIOX_TUNING_STOCK; profile<=AUDIOX_TUNING_WARM; ++profile) {
        for (size_t i=0;i<sizeof(cases)/sizeof(cases[0]);++i) {
            PersonalEq eq;
            assert(peq_init(&eq)==0);
            (void)peq_sample(&eq,0,0.5);
            (void)peq_sample(&eq,1,-0.25);
            PersonalEq before=eq;
            uint64_t rd=123;
            uint32_t acc=60,out_rd=22,out_wr=400;
            audiox_prepare_stream_start((AudioxTuning)profile,&eq,&rd,&acc,
                &out_rd,&out_wr,cases[i].write,960);
            assert(rd==cases[i].expected);
            assert(acc==0 && out_rd==0 && out_wr==0);
            if (profile==AUDIOX_TUNING_WARM) peq_reset(&before);
            assert(memcmp(&eq,&before,sizeof(eq))==0);
        }
    }
}

static void test_custom_config(void) {
    AudioxTuningConfig c=audiox_config_default(AUDIOX_TUNING_STOCK), round;
    assert(audiox_config_parse("1 warm stock", &c)==0);
    assert(c.profile==AUDIOX_TUNING_NATIVE && c.responsive && !memcmp(c.gains,eq_db,sizeof(eq_db)));
    assert(audiox_config_parse("1 custom stock 0 1 2 3 4 5 6 7 8 9",&c)==0);
    assert(c.profile==AUDIOX_TUNING_CUSTOM && c.responsive && c.gains[9]==9);
    assert(audiox_config_parse("1 native stock 0 1 2 3 4 5 6 7 8 9",&c)==0);
    assert(c.profile==AUDIOX_TUNING_NATIVE && c.responsive && c.gains[7]==7);
    c=audiox_config_default(AUDIOX_TUNING_NATIVE);
    const double measured[]={0,0,0,0,0,0,0,-10,-6,-3};
    assert(c.responsive && !memcmp(c.gains,measured,sizeof(measured)));
    assert(audiox_config_parse("1 stock responsive", &c)==0);
    assert(c.profile==AUDIOX_TUNING_STOCK && c.responsive && c.gains[0]==0);
    const char *valid="1 custom responsive 12 -12 6 -6 4 -4 1 -1 0 0.5";
    assert(audiox_config_parse(valid,&c)==0);
    assert(c.profile==AUDIOX_TUNING_CUSTOM && c.gains[9]==0.5);
    char text[AUDIOX_CONFIG_BYTES];
    assert(audiox_config_format(&c,text,sizeof(text))>0);
    assert(audiox_config_parse(text,&round)==0 && audiox_config_equal(&c,&round));
    const char *invalid[]={"2 stock stock","1 other stock","1 warm other",
        "1 stock stock extra","1 custom stock 1 2 3","1 custom stock 0 0 0 0 0 0 0 0 0 NaN",
        "1 custom stock 0 0 0 0 0 0 0 0 0 inf","1 custom stock 0 0 0 0 0 0 0 0 0 13",
        "1 custom stock 0 0 0 0 0 0 0 0 0 -13",
        "1 custom stock 0 0 0 0 0 0 0 0 0 0 extra","1 custom stock 0 0 0 0 0 0 0 0 0 1x"};
    for(size_t i=0;i<sizeof(invalid)/sizeof(invalid[0]);i++) {
        assert(audiox_config_parse(invalid[i],&round)!=0);
        assert(audiox_config_equal(&c,&round)); // invalid parse is transactional
    }
    PersonalEq eq;
    assert(audiox_config_prepare(&c,&eq)==0);
    for(unsigned band=0;band<PEQ_N;band++) {
        double in_e=0,out_e=0;
        peq_reset(&eq);
        for(unsigned j=0;j<144000;j++) {
            double x=.05*sin(2*PEQ_PI*eq_hz[band]*j/PEQ_FS);
            double y=peq_sample(&eq,0,x);
            if(j>=96000){in_e+=x*x;out_e+=y*y;}
        }
        assert(fabs(10*log10(out_e/in_e)-20*log10(eq.preamp)-c.gains[band])<0.12);
    }
    double eps=0;
    for(unsigned j=0;j<=4096;j++){
        double hz=10*pow(2399.0,(double)j/4096.0);
        eps=fmax(eps,peq_response(&eq,hz)+20*log10(eq.preamp));
    }
    assert(eps<0.01); // automatic headroom is nonpositive on dense independent grid
    for(unsigned i=0;i<100;i++) {
        for(unsigned j=0;j<PEQ_N;j++)c.gains[j]=(double)((int)((i*17+j*31)%49)-24)*0.5;
        assert(audiox_config_prepare(&c,&eq)==0);
        for(unsigned j=0;j<PEQ_N;j++)assert(fabs(peq_response(&eq,eq_hz[j])-c.gains[j])<0.02);
    }
    char path[]="/tmp/opd-audiox-config-test.XXXXXX";
    int fd=mkstemp(path);assert(fd>=0);close(fd);
    assert(audiox_config_write(path,&c)==0 && audiox_config_read(path,&round)==0 && audiox_config_equal(&c,&round));
    struct timespec revision;
    assert(audiox_config_read_revision(path,&round,&revision)==0);
    assert(audiox_same_revision(revision,revision));
    struct timespec retry=revision;retry.tv_sec++;
    assert(!audiox_same_revision(revision,retry));
    fail_sync=1;
    AudioxTuningConfig replacement=audiox_config_default(AUDIOX_TUNING_STOCK);
    assert(audiox_config_write(path,&replacement)!=0);
    assert(audiox_config_read(path,&round)==0 && audiox_config_equal(&c,&round));
    int locked=audiox_config_open(path,O_RDWR,LOCK_EX);assert(locked>=0);
    assert(audiox_config_read(path,&round)!=0);close(locked);
    char linkpath[128];snprintf(linkpath,sizeof(linkpath),"%s.link",path);
    assert(symlink(path,linkpath)==0);
    assert(audiox_config_read(linkpath,&round)!=0 && audiox_config_write(linkpath,&c)!=0);
    unlink(linkpath);unlink(path);
}
typedef struct { AudioxEqMailbox *mailbox; } StressArg;
static void *mail_producer(void *opaque) {
    StressArg *a=opaque;
    for(unsigned i=1;i<=10000;i++){
        PersonalEq eq={0};eq.preamp=i;
        for(unsigned j=0;j<PEQ_N;j++)eq.b[j].b0=i+j;
        while(!audiox_mailbox_publish(a->mailbox,AUDIOX_TUNING_CUSTOM,&eq))sched_yield();
    } return NULL;
}
static void test_live_transition(void) {
    AudioxEqMailbox m;audiox_mailbox_init(&m);
    PersonalEq zero={0};AudioxLiveEq rt;
    audiox_live_eq_init(&rt,AUDIOX_TUNING_STOCK,&zero);
    float in[960], stock[960],out[960];
    for(unsigned i=0;i<960;i++)in[i]=stock[i]=.4f;
    audiox_live_eq_render(&rt,in,stock,out,480);
    assert(!memcmp(stock,out,sizeof(out)));
    // A native GEQ stream renders as stock. Keep queued frames within an
    // epoch and discard them on rapid restart, mid-callback restart or drift.
    uint32_t epoch=4,acc=61,head=22,tail=400;
    uint64_t rd=99;
    audiox_sync_stream(&rt,&m,&epoch,4,500,0,&rd,&acc,&head,&tail);
    assert(head==22 && tail==400 && acc==61 && rd==99);
    for(unsigned n=0;n<3;++n) {
        head=22;tail=400;acc=61;
        uint32_t observed=n==2 ? 6 : 5+n;
        audiox_sync_stream(&rt,&m,&epoch,observed,500+n,n==2,&rd,&acc,&head,&tail);
        assert(!head && !tail && !acc && rd==500+n && epoch==observed);
    }
    AudioxTuningConfig custom=audiox_config_default(AUDIOX_TUNING_CUSTOM);
    PersonalEq eq;assert(audiox_config_prepare(&custom,&eq)==0);
    assert(audiox_mailbox_publish(&m,AUDIOX_TUNING_CUSTOM,&eq)==1);
    assert(audiox_mailbox_publish(&m,AUDIOX_TUNING_WARM,&eq)==0);
    audiox_live_eq_accept(&rt,&m,0);assert(rt.fading && audiox_live_eq_needs_stock(&rt));
    assert(!audiox_update_vendor(AUDIOX_TUNING_CUSTOM));
    assert(audiox_update_vendor(AUDIOX_TUNING_STOCK) && audiox_update_vendor(AUDIOX_TUNING_NATIVE));
    AudioxLiveEq endpoint=rt;
    stock[0]=.1f;
    audiox_live_eq_render(&endpoint,in,stock,out,480);
    assert(fabsf(out[0]-.1f)<.001f);
    stock[0]=.4f;
    AudioxLiveEq failed=rt;
    failed.next.preamp=.5;
    audiox_live_eq_render(&failed,in,NULL,out,480);
    assert(fabsf(out[958]-.35f)<.001f); // 25% blend of dry .4 and local .2
    float previous=.4f;
    for(unsigned block=0;block<4;block++){
        audiox_live_eq_render(&rt,in,stock,out,480);
        for(unsigned i=0;i<960;i+=2){
            assert(isfinite(out[i]) && fabsf(out[i]-previous)<.002f && out[i]==out[i+1]);
            previous=out[i];
        }
    }
    assert(!rt.fading && rt.profile==AUDIOX_TUNING_CUSTOM && !audiox_live_eq_needs_stock(&rt));
    assert(fabsf(previous-.4f*(float)eq.preamp)<.001f);
    assert(audiox_mailbox_publish(&m,AUDIOX_TUNING_STOCK,&zero)==1);
    audiox_live_eq_accept(&rt,&m,0);assert(rt.fading);
    audiox_live_eq_reset(&rt);assert(rt.profile==AUDIOX_TUNING_STOCK && !rt.fading);
    audiox_live_eq_render(&rt,in,stock,out,480);assert(!memcmp(stock,out,sizeof(out)));
    // Stress producer/consumer ownership; prove every immutable frame arrives
    // intact and in order without a mutex or unbounded queue in the callback.
    pthread_t thread;StressArg a={&m};assert(pthread_create(&thread,NULL,mail_producer,&a)==0);
    for(unsigned i=1;i<=10000;i++){
        AudioxTuning p;PersonalEq next;
        while(!audiox_mailbox_take(&m,&p,&next))sched_yield();
        assert(p==AUDIOX_TUNING_CUSTOM && next.preamp==i);
        for(unsigned j=0;j<PEQ_N;j++)assert(next.b[j].b0==i+j);
    }
    assert(pthread_join(thread,NULL)==0);
}
int main(void) {
    test_custom_config();
    AudioxTuningConfig native, native_round;
    PersonalEq native_eq;
    char native_buf[AUDIOX_CONFIG_BYTES];
    assert(audiox_config_parse("1 native responsive 0.5 2 0 -0.5 1 -3 -5.5 -8.5 -9 -8",&native)==0);
    assert(native.profile==AUDIOX_TUNING_NATIVE && native.responsive);
    assert(audiox_config_prepare(&native,&native_eq)==0);
    assert(fabs(20*log10(native_eq.preamp)+2)<1e-9);
    assert(audiox_config_format(&native,native_buf,sizeof(native_buf))>0);
    assert(audiox_config_parse(native_buf,&native_round)==0 && audiox_config_equal(&native,&native_round));
    assert(audiox_render_mode(AUDIOX_TUNING_NATIVE,0)==AUDIOX_RENDER_STOCK);
    assert(audiox_render_mode(AUDIOX_TUNING_NATIVE,1)==AUDIOX_RENDER_BYPASS);
    assert(audiox_config_parse("1 native stock 1 2 3 4 5 6 7 8 9 13",&native_round)!=0);
    assert(audiox_config_parse("1 native stock 0 0 0",&native_round)!=0);
    test_live_transition();
    test_start_prefill();
    test_map();
    // Independent expected values: opt-in profile specification and the
    // measured, rounded dB values of the OPD2515 17-step prototype.
    const double hz[] = {31,62,125,250,500,1000,2000,4000,8000,16000};
    const double expected[] = {0.5,2,0,-0.5,1,-3,-5.5,-8.5,-9,-8};
    assert(audiox_render_mode(AUDIOX_TUNING_STOCK,0)==AUDIOX_RENDER_STOCK);
    assert(audiox_render_mode(AUDIOX_TUNING_STOCK,1)==AUDIOX_RENDER_BYPASS);
    assert(audiox_render_mode(AUDIOX_TUNING_WARM,0)==AUDIOX_RENDER_WARM);
    assert(audiox_render_mode(AUDIOX_TUNING_WARM,1)==AUDIOX_RENDER_BYPASS);
    assert(fabs(audiox_warm_target_db(1.0f/16)+37.5)<0.001);
    assert(fabs(audiox_warm_target_db(0.25f)+26.7)<0.2);
    assert(fabs(audiox_warm_target_db(0.50f)+14.9)<0.2);
    assert(fabs(audiox_warm_target_db(0.75f)+6.0)<0.2);
    assert(audiox_warm_target_db(1.0f)==0);
    assert(audiox_warm_target_db(NAN)==-37.5f);
    assert(audiox_warm_target_db(-1)==-37.5f);
    assert(audiox_warm_target_db(2)==0);
    for(int i=2;i<=16;i++)
        assert(audiox_warm_target_db(i/16.0f)>audiox_warm_target_db((i-1)/16.0f));
    assert(audiox_warm_target_db(2/16.0f)-audiox_warm_target_db(1/16.0f)>
           2*(audiox_warm_target_db(1)-audiox_warm_target_db(15/16.0f)));

    PersonalEq eq;
    assert(peq_init(&eq)==0);
    for(int band=0;band<10;band++) {
        peq_reset(&eq);
        double input_energy=0, output_energy=0;
        for(unsigned base=0;base<144000;base+=480) {
            float in[960],out[960];
            for(unsigned j=0;j<480;j++) {
                in[2*j]=(float)(0.1*sin(2*3.14159265358979323846*hz[band]*(base+j)/48000));
                in[2*j+1]=0;
            }
            peq_block(&eq,in,out,480);
            for(unsigned j=0;j<480;j++) {
                assert(isfinite(out[2*j]) && out[2*j+1]==0);
                if(base>=96000) {
                    input_energy+=(double)in[2*j]*in[2*j];
                    output_energy+=(double)out[2*j]*out[2*j];
                }
            }
        }
        // Actual rendered signal RMS gain, accounting for fixed headroom.
        const double measured=10*log10(output_energy/input_energy)+3;
        printf("%5.0f Hz: expected %+5.1f, measured %+6.2f dB\n",hz[band],expected[band],measured);
        assert(fabs(measured-expected[band])<0.1);
    }
    double peak=-100;
    for(int i=0;i<=2400;i++){
        double freq=20*pow(23900.0/20,i/2400.0);
        peak=fmax(peak,peq_response(&eq,freq)-3);
    }
    assert(peak<=0);
    peq_reset(&eq);
    float in[960]={0}, out[960];
    peq_block(&eq,in,out,480);
    for(unsigned i=0;i<960;i++)assert(out[i]==0);
    // Invalid and hot input are finite and bounded, either channel independent.
    in[0]=NAN;in[1]=INFINITY;in[2]=1.0f;in[3]=-1.0f;
    peq_block(&eq,in,out,480);
    for(unsigned i=0;i<960;i++)assert(isfinite(out[i]) && fabsf(out[i])<=1);
    peq_reset(&eq);
    memset(in,0,sizeof(in));peq_block(&eq,in,out,480);
    for(unsigned i=0;i<960;i++)assert(out[i]==0);
    // Exercise the exact route used by the daemon, including bypass and a
    // generation reset with old queued frames and nonzero IIR history.
    in[0]=0.5f;in[1]=-0.5f;
    assert(audiox_process_tuning(&eq,AUDIOX_RENDER_BYPASS,in,out,480)==1);
    assert(memcmp(in,out,sizeof(in))==0);
    assert(audiox_process_tuning(&eq,AUDIOX_RENDER_STOCK,in,out,480)==0);
    assert(audiox_process_tuning(&eq,AUDIOX_RENDER_WARM,in,out,480)==1);
    assert(memcmp(in,out,sizeof(in))!=0);
    uint64_t rd=123;uint32_t acc=60,out_rd=22,out_wr=400;
    audiox_reset_warm_stream(&eq,&rd,&acc,&out_rd,&out_wr,1500);
    assert(rd==1500 && acc==0 && out_rd==0 && out_wr==0);
    memset(in,0,sizeof(in));
    assert(audiox_process_tuning(&eq,AUDIOX_RENDER_WARM,in,out,480)==1);
    for(unsigned i=0;i<960;i++)assert(out[i]==0);
    puts("PASS: stock/warm regression, custom response/headroom, versioned config I/O, 40ms crossfade, 10000 lock-free mailbox exchanges, volume mapping, stereo isolation and reset");
    return 0;
}
