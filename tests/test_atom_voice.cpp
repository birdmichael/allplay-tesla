#include "atom_voice.h"
#include <algorithm>
#include <cassert>
#include <cmath>
#include <cstdio>
#include <cstdint>
int main(){
    for(int call=0;call<2;call++) {
        allplay::AtomVoice session;
        int16_t mic[480]{}, playback[960]{};
        for(int i=0;i<80;i++) {
            for(int j=0;j<480;j++) {
                int16_t v=i>20 && i<60 ? int16_t(1300*std::sin(0.063*j)) : 0;
                playback[j*2]=playback[j*2+1]=v;
                mic[j]=v/2;
            }
            allplay::AtomVoice::played(playback,480);
            assert(session.clean(mic,480));
        }
        assert(!session.clean(mic,479));
    }
    puts("OK: bounded 48 kHz reference, silence, capture and session recreation");
}
