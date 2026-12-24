#include "vkcompose-protocol.h"
#include <string.h>

int vc_parse(const void *bytes,size_t size,struct vc_snapshot *out) {
    if (!bytes || !out || ((uintptr_t)bytes&3u) || size<4096 || size>VC_MAX_BYTES || (size&4095u)) return 0;
    const uint32_t *w=bytes;
    unsigned width=w[2],height=w[3],n=w[4],total=w[5];
    if (w[0]!=VC_MAGIC || w[1]!=VC_VERSION || w[6] || w[7] ||
        !width || width>VC_MAX_EXTENT || !height || height>VC_MAX_EXTENT ||
        n<2 || n>VC_MAX_LAYERS || total>size/4 || total<VC_HEADER+VC_DESC*n ||
        ((total*4u+4095u)&~4095u)!=size) return 0;
    unsigned next=VC_HEADER+VC_DESC*n;
    for (unsigned i=0;i<n;++i) {
        const uint32_t *d=w+VC_HEADER+VC_DESC*i;
        unsigned x=d[0],y=d[1],dx=d[2],dy=d[3],off=d[4];
        if (x>=width || y>=height || !dx || !dy || dx>width-x || dy>height-y ||
            off!=next || off>total || dx*dy>total-off) return 0;
        next+=dx*dy;
    }
    if (next!=total) return 0;
    for (size_t i=(size_t)total*4;i<size;++i)
        if (((const uint8_t*)bytes)[i]) return 0; // only zero page padding permitted
    *out=(struct vc_snapshot){w,width,height,n,total};
    return 1;
}
static void pixel(uint8_t *out,uint32_t rgb) {
    out[0]=(uint8_t)(rgb>>16);out[1]=(uint8_t)(rgb>>8);out[2]=(uint8_t)rgb;out[3]=255;
}
int vc_reference(const struct vc_snapshot *f,uint8_t *rgba,struct vc_stats *stats) {
    // Independent CPU painter's-order reference: not the shader's per-pixel layer scan.
    uint8_t coverage[VC_MAX_EXTENT*VC_MAX_EXTENT]={0}, owner[VC_MAX_EXTENT*VC_MAX_EXTENT]={0};
    unsigned pixels=f->width*f->height;
    for (unsigned i=0;i<pixels;++i) pixel(rgba+4*i,0x19283a);
    for (unsigned layer=0;layer<f->layers;++layer) {
        const uint32_t *d=f->words+VC_HEADER+VC_DESC*layer;
        for (unsigned sy=0;sy<d[3];++sy) for (unsigned sx=0;sx<d[2];++sx) {
            unsigned target=(d[1]+sy)*f->width+d[0]+sx;
            pixel(rgba+4*target,f->words[d[4]+sy*d[2]+sx]);
            ++coverage[target];owner[target]=(uint8_t)(layer+1);
        }
    }
    unsigned seen=0,overlap=0,visible=0;
    for (unsigned i=0;i<pixels;++i) {
        if (coverage[i]>=2) ++overlap;
        if (owner[i]) seen|=1u<<(owner[i]-1);
    }
    for (;seen;seen>>=1) visible+=seen&1u;
    *stats=(struct vc_stats){overlap,visible,pixels};
    return overlap>0 && visible>=2;
}
int vc_fixture_contents(const struct vc_snapshot *f) {
    // Only the diagnostic's two genuine App-created buffers qualify the IPC-only profile.
    if (f->width!=64 || f->height!=64 || f->layers!=2) return 0;
    const unsigned xy[2][2]={{8,8},{20,16}}, colors[2]={0x11aa55,0x3366ee};
    for (unsigned i=0;i<2;++i) {
        const uint32_t *d=f->words+VC_HEADER+VC_DESC*i;
        if (d[0]!=xy[i][0] || d[1]!=xy[i][1] || d[2]!=24 || d[3]!=24) return 0;
        for (unsigned j=0;j<24*24;++j)
            if ((f->words[d[4]+j]&0xffffffu)!=colors[i]) return 0;
    }
    return 1;
}
