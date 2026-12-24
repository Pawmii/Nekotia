// CPU-only parser/geometry fixture; no Vulkan headers, loader or GPU.
#include "vkcompose-protocol.h"
#include <assert.h>
#include <string.h>
int main(void) {
    uint32_t words[2048]={VC_MAGIC,VC_VERSION,64,64,2,VC_HEADER+2*VC_DESC+2*24*24,0,0,
        8,8,24,24,18,20,16,24,24,18+24*24};
    for(unsigned i=0;i<24*24;++i) {words[18+i]=0x11aa55;words[18+24*24+i]=0x3366ee;}
    uint8_t reference[64*64*4];struct vc_snapshot f;struct vc_stats s;
    assert(vc_parse(words,sizeof(words),&f)&&vc_fixture_contents(&f)&&vc_reference(&f,reference,&s));
    assert(s.overlap==192&&s.visible_layers==2&&s.pixels==4096);
    assert(!vc_parse(words,4096,&f)&&!vc_parse((uint8_t*)words+1,sizeof(words)-1,&f));
    uint32_t old=words[12];words[12]=19;assert(!vc_parse(words,sizeof(words),&f));words[12]=old;
    old=words[10];words[10]=UINT32_MAX;assert(!vc_parse(words,sizeof(words),&f));words[10]=old;
    old=words[5];words[5]++;assert(!vc_parse(words,sizeof(words),&f));words[5]=old;
    words[2047]=1;assert(!vc_parse(words,sizeof(words),&f));words[2047]=0;
    words[13]=8;words[14]=8;assert(vc_parse(words,sizeof(words),&f)&&!vc_reference(&f,reference,&s));
}
