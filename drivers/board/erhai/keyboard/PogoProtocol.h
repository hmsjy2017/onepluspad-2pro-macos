// SPDX-License-Identifier: GPL-2.0-only
// Adapted from drivers/input/keyboard/oneplus-pogo-keyboard.c,
// linux-sm8750 658c139dd9f3f51acd019545febb65f7a7956be2. The touchpad switch
// follows the vendor driver named at touchpadDisabled().
#pragma once
#include <stdint.h>
#include <stddef.h>
namespace erhaiwire {
constexpr uint8_t host = 0xa2, cover = 0xa1;
inline uint16_t crc16(const uint8_t *data, size_t length) {
    uint16_t crc=0xc596;
    while(length--) {
        crc ^= uint16_t(*data++) << 8;
        for(unsigned bit=0;bit<8;++bit) crc=uint16_t((crc<<1)^((crc&0x8000)?0x8005:0));
    }
    return crc;
}
inline unsigned emit(uint8_t (&wire)[32],uint8_t cmd,const uint8_t *data,unsigned size,uint16_t &crc) {
    if(size>8) return 0;
    unsigned i=0;
    for(;i<8;++i) wire[i]=0x55;
    wire[i++]=0xf1; wire[i++]=host; wire[i++]=cover; wire[i++]=cmd; wire[i++]=size;
    for(unsigned n=0;n<size;++n) wire[i++]=data[n];
    crc=crc16(wire+8,5+size);
    wire[i++]=crc>>8;wire[i++]=crc;wire[i++]=0xfe;
    for(unsigned n=0;n<4;++n) wire[i++]=0xaa;
    return i;
}
inline unsigned little16(const uint8_t *p) { return p[0]|unsigned(p[1])<<8; }
// The cover's own touchpad switch (vendor pogo_keyboard_core.c, OnePlusOSS
// android_kernel_modules_and_devicetree_oneplus_sm8750 cc463675855a): the byte
// after the MAC address of a power-on sync (01 02 brand mac[6] state) or of a
// heartbeat (05 02 status brand mac[6] state), and the general report
// 3b 03 0c 01 state. 1 means switched off.
inline int touchpadDisabled(const uint8_t *d,unsigned n) {
    if(n>9 && d[0]==1 && d[1]==2) return d[9];
    if(n>10 && d[0]==5 && d[1]==2) return d[10];
    return -1;
}
inline int touchpadStatus(const uint8_t *d,unsigned n) {
    return n>=3 && d[0]==0x0c && d[1]==1 ? d[2] : -1;
}
// General command 0x3a, sub-command 0x11 with 0: switch the touchpad on.
constexpr uint8_t touchpadOn[3]={0x11,0x01,0x00};
struct Parser {
    uint8_t frame[265];
    unsigned used,sync,crcErrors,badTail;
    unsigned touchHeaders,touchCrcErrors,touchBadTail;
    // Bytes outside any frame other than the 0x55/0xaa fill, and the last 16 of them.
    unsigned junk; uint8_t junkTail[16];
    void reset() { used=sync=0; }
    bool push(uint8_t b) {
        if(!used) {
            if(b==0x55) { if(sync<8) ++sync; return false; }
            if((b==0xf1||b==0xf2) && sync>=4) frame[used++]=b;
            else if(b!=0xaa) junkTail[junk++%16]=b;
            sync=0; return false;
        }
        frame[used++]=b;
        const bool touch=used>=5 && frame[1]==cover && frame[2]==host && frame[3]==3;
        if(used==5 && touch)++touchHeaders;
        if(used<5 || used<10u+frame[4]) return false;
        const unsigned n=5+frame[4]; used=0;
        if(frame[n+2]!=0xfe || frame[n+3]!=0xaa || frame[n+4]!=0xaa) { ++badTail; if(touch)++touchBadTail; return false; }
        if(crc16(frame,n)!=(unsigned(frame[n])<<8|frame[n+1])) { ++crcErrors; if(touch)++touchCrcErrors; return false; }
        return true;
    }
};
// The two top-row packets describe one physical keyboard. Interpret Fn on the
// original press; a held key must not change its usage until it is released.
struct KeyState {
    uint8_t boot[8], mapped[256], previous[8];
    uint16_t media[2], oldMedia[2], mediaAsKey[2], mediaAsConsumer[2];
    static uint8_t fnKeyboard(uint8_t v) {
        switch(v) {case 0x46:return 0x3e;case 0x68:return 0x3c;case 0x6b:case 0x6c:return 0x3d;case 0x73:return 0x3f;default:return v;}
    }
    static uint8_t fnConsumer(uint16_t v) {
        switch(v) {
        case 0x006f:return 0x3b;case 0x0070:return 0x3a;case 0x00b5:return 0x42;
        case 0x00b6:return 0x40;case 0x00cd:return 0x41;case 0x00e2:return 0x43;
        case 0x00e9:return 0x45;case 0x00ea:return 0x44;case 0x038e:return 0x3f;
        case 0x0391:return 0x3c;case 0x0392:return 0x3d;default:return 0;
        }
    }
    bool fn() const {
        for(unsigned i=2;i<8;++i) if(boot[i]==0x72) return true;
        return media[0]==0x1d0 || media[1]==0x1d0;
    }
    void keyboard(const uint8_t *d) {
        for(unsigned i=0;i<8;++i){previous[i]=boot[i];boot[i]=d[i];}
        for(unsigned i=2;i<8;++i) {
            uint8_t k=boot[i]; bool held=false;
            for(unsigned j=2;j<8;++j) held|=k==previous[j];
            if(k && !held) mapped[k]=fn()?fnKeyboard(k):k;
        }
    }
    void consumer(const uint8_t *d) {
        uint16_t oldKeys[2]={mediaAsKey[0],mediaAsKey[1]}, oldUsages[2]={mediaAsConsumer[0],mediaAsConsumer[1]};
        for(unsigned i=0;i<2;++i){oldMedia[i]=media[i];media[i]=little16(d+i*2);}
        for(unsigned i=0;i<2;++i) {
            const unsigned v=media[i];
            int old= v && v==oldMedia[0]?0:v && v==oldMedia[1]?1:-1;
            if(old>=0){mediaAsKey[i]=oldKeys[old];mediaAsConsumer[i]=oldUsages[old];continue;}
            unsigned k=fn()?fnConsumer(v):0;
            if(v==0x224) k=0x29; // physical Escape uses the consumer Back code
            if(v==0x390) k=0x90; // language switch (LANG1)
            mediaAsKey[i]=k;
            unsigned usage=v;
            if(v==0x38e) usage=0x19e; // AL Terminal Lock
            if(v==0x393) usage=0x221; // AC Search
            if(v==0x394) usage=0x232; // AC View Toggle
            mediaAsConsumer[i]=k || v==0x1d0 || usage>0x3ff ? 0 : usage;
        }
    }
    void reports(uint8_t (&keys)[9],uint8_t (&usage)[5]) const {
        keys[0]=5; keys[1]=boot[0]; keys[2]=0;
        unsigned n=3;
        for(unsigned i=2;i<8;++i) if(boot[i] && boot[i]!=0x72) keys[n++]=mapped[boot[i]];
        for(unsigned i=0;i<2 && n<9;++i) if(mediaAsKey[i]) keys[n++]=uint8_t(mediaAsKey[i]);
        while(n<9) keys[n++]=0;
        usage[0]=6;
        for(unsigned i=0;i<2;++i){usage[1+2*i]=uint8_t(mediaAsConsumer[i]);usage[2+2*i]=mediaAsConsumer[i]>>8;}
    }
};
struct PointerState {
    struct Finger { int x,y; bool down; } finger[5];
    unsigned active,buttons; int cx,cy,carryX,carryY,dragId;
    void release() { for(auto &f:finger) f.down=false; active=buttons=0;carryX=carryY=0;dragId=-1; }
    bool update(const uint8_t *d,unsigned n,uint8_t (&out)[7]) {
        if(n<2 || d[n-2]>5 || 5u*d[n-2]+2>n) return false;
        Finger prior[5];
        for(unsigned i=0;i<5;++i)prior[i]=finger[i];
        for(unsigned i=0;i<d[n-2];++i) {
            const uint8_t *s=d+5*i; unsigned id=s[0]>>4;
            if(id<5) finger[id]={int(little16(s+1)),int(little16(s+3)),bool(s[0]&2)};
        }
        unsigned mask=0,count=0;
        int x=0,y=0;
        for(unsigned i=0;i<5;++i) if(finger[i].down){mask|=1u<<i;++count;x+=finger[i].x;y+=finger[i].y;}
        if(count){x/=int(count);y/=int(count);}
        unsigned button=bool(d[n-1]&3);
        int dx=0,dy=0,wheel=0,pan=0;
        if(button && count) {
            // Keep following the moving finger through a mechanical click while a thumb rests on the pad.
            if(!buttons || dragId<0 || !finger[dragId].down) {
                dragId=-1;unsigned travel=0;
                for(unsigned i=0;i<5;++i) if(finger[i].down && prior[i].down) {
                    int mx=finger[i].x-prior[i].x, my=finger[i].y-prior[i].y;
                    unsigned dist=unsigned(mx<0?-mx:mx)+unsigned(my<0?-my:my);
                    if(dragId<0 || dist>travel){dragId=int(i);travel=dist;}
                }
            }
            if(dragId>=0 && prior[dragId].down) {dx=finger[dragId].x-prior[dragId].x;dy=finger[dragId].y-prior[dragId].y;}
        } else {
            dragId=-1;
            if(mask==active && count==1){dx=x-cx;dy=y-cy;}
        }
        if(mask==active && count==2 && !button) {
            // One wheel detent per 3 mm of accumulated contact travel.
            int totalX=carryX+x-cx,totalY=carryY+y-cy;
            pan=totalX/69;wheel=-totalY/69;carryX=totalX%69;carryY=totalY%69;
        } else {carryX=carryY=0;}
        bool send=button!=buttons || dx || dy || wheel || pan;
        active=mask;buttons=button;cx=x;cy=y;
        out[0]=button;out[1]=uint8_t(dx);out[2]=uint16_t(dx)>>8;out[3]=uint8_t(dy);out[4]=uint16_t(dy)>>8;
        out[5]=uint8_t(wheel);out[6]=uint8_t(pan);
        return send;
    }
};
// Once detach is confirmed (GPIO96 high across debounce), relax unpowered polling from 20 ms (50 Hz)
// to 250 ms (4 Hz, hall open/unknown) or 500 ms (2 Hz, hall closed); snap back to 20/50 ms on any low sample.
inline unsigned unpoweredPollMs(bool low, bool recheck, unsigned highs, int hallOpen) {
    if (low || recheck || highs < 3u) return recheck ? 50u : 20u;
    return hallOpen == 0 ? 500u : 250u;
}
}
