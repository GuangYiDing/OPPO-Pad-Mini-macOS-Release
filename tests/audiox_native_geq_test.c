// SPDX-License-Identifier: BSD-2-Clause-Patent
// Requires the user's extracted firmware; no vendor material is included.
// The test invokes DSP operations inside assertions, even in release builds.
#ifdef NDEBUG
#undef NDEBUG
#endif
#include "audiox_engine.h"
#include "audiox_custom_tuning.h"
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

static const double hz[10]={31,62,125,250,500,1000,2000,4000,8000,16000};
static const double warm[10]={0.5,2,0,-0.5,1,-3,-5.5,-8.5,-9,-8};
static const double flat[10]={0};
static void measure(AudioxEngine *e,double amp[10]) {
    double ss[10]={0},cc[10]={0};
    float in[960],out[960];
    for(int b=0;b<240;b++){
        for(int i=0;i<480;i++){
            double v=0,t=(b*480+i)/48000.0;
            for(int j=0;j<10;j++)v+=.003*sin(6.283185307179586*hz[j]*t+j*.7);
            in[i*2]=in[i*2+1]=(float)v;
        }
        assert(audiox_engine_process_f32_480(e,in,out)==0);
        for(int i=0;i<960;i++)assert(isfinite(out[i]) && fabsf(out[i])<=1);
        if(b>=140)for(int i=0;i<480;i++){
            double t=(b*480+i)/48000.0,y=out[i*2]+out[i*2+1];
            for(int j=0;j<10;j++) {
                double phase=6.283185307179586*hz[j]*t;
                ss[j]+=y*sin(phase);cc[j]+=y*cos(phase);
            }
        }
    }
    for(int j=0;j<10;j++)amp[j]=hypot(ss[j],cc[j]);
}
int main(int argc,char **argv) {
    if (argc == 1) {
        // Public CI has no vendor library. Check the actual configuration API.
        AudioxTuningConfig config = audiox_config_default(AUDIOX_TUNING_NATIVE);
        PersonalEq eq;
        assert(audiox_config_prepare(&config, &eq) == 0 && eq.preamp == 1);
        assert(audiox_engine_configure_geq(NULL, AUDIOX_SCENE_MUSIC, 12, 0, config.gains) != 0);
        puts("PASS: native GEQ defaults and null engine rejection (no firmware)");
        return 0;
    }
    assert(argc == 2 || argc == 3);
    if (argc == 3) {
        // Music index 12 is the measured responsive 50% operating point.
        AudioxTuningConfig config;
        PersonalEq eq;
        if (audiox_config_read(argv[2], &config) != 0) {
            fprintf(stderr, "Cannot load reference preset %s\n", argv[2]);
            return 1;
        }
        assert(config.profile == AUDIOX_TUNING_NATIVE && config.responsive);
        assert(audiox_config_prepare(&config, &eq) == 0 && eq.preamp == 1.0);
        AudioxEngine *stock = audiox_engine_create(argv[1], AUDIOX_SCENE_MUSIC, 12, 0);
        AudioxEngine *trial = audiox_engine_create(argv[1], AUDIOX_SCENE_MUSIC, 12, 0);
        assert(stock && trial);
        assert(audiox_engine_configure_geq(trial, AUDIOX_SCENE_MUSIC, 12, 0, config.gains) == 0);
        double baseline[10], result[10];
        measure(stock, baseline);
        measure(trial, result);
        const double target[10] = {0, 0, 0, 0, 0, 0, 0, -10, -6, -3};
        for (int i = 0; i < 10; ++i) {
            double delta = 20 * log10(result[i] / baseline[i]);
            printf("Music %.0f Hz change %.3f dB\n", hz[i], delta);
            assert(config.gains[i] == target[i] && fabs(delta - target[i]) < 0.25);
        }
        audiox_engine_destroy(trial);
        audiox_engine_destroy(stock);
    }
    for(int sc=0;sc<AUDIOX_SCENE_COUNT;sc++){
        AudioxScene scene=(AudioxScene)sc;
        AudioxEngine *a=audiox_engine_create(argv[1],scene,8,0);
        AudioxEngine *b=audiox_engine_create(argv[1],scene,8,0);
        assert(a && b && audiox_engine_native_geq_supported(a));
        assert(audiox_engine_configure_geq(a,scene,8,0,flat)==0);
        assert(audiox_engine_configure_geq(b,scene,8,0,warm)==0);
        double before[10],after[10];
        measure(a,before);measure(b,after);
        double worst=0;
        for(int i=0;i<10;i++){
            assert(isfinite(before[i]) && before[i]>0 && isfinite(after[i]) && after[i]>0);
            double delta=20*log10(after[i]/before[i]);
            worst=fmax(worst,fabs(delta-warm[i]));
        }
        printf("%s ten-band max error %.3f dB\n",audiox_scene_name(scene),worst);fflush(stdout);
        assert(worst<0.25);
        // Exercise all five preset levels and every volume index with native EQ.
        float in[960],out[960];for(int i=0;i<960;i++)in[i]=.05f*sinf(i*.1f);
        for(int idx=0;idx<=16;idx++){
            assert(audiox_engine_configure_geq(b,scene,idx,0,warm)==0);
            for(int j=0;j<4;j++)assert(audiox_engine_process_f32_480(b,in,out)==0);
        }
        // A stock switch must rebuild the untouched vendor preset.
        assert(audiox_engine_configure(b,scene,8,0)==0);
        AudioxEngine *fresh=audiox_engine_create(argv[1],scene,8,0);assert(fresh);
        measure(b,before);measure(fresh,after);
        for(int i=0;i<10;i++)assert(fabs(20*log10(after[i]/before[i]))<0.1);
        double bad[10]={0};bad[5]=NAN;
        assert(audiox_engine_configure_geq(b,scene,8,0,bad)!=0);
        assert(audiox_engine_process_f32_480(b,in,out)==0);
        audiox_engine_destroy(fresh);audiox_engine_destroy(a);audiox_engine_destroy(b);
    }
    puts("PASS: native EQ six scenes / all volume indices / stock restoration / invalid input rejection");
    return 0;
}
