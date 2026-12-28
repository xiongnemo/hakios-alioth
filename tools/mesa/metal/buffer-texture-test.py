#!/usr/bin/env python3
"""Exercise the real blit gates and packet inputs with a host memory backend."""
from pathlib import Path
import os
import shlex
import subprocess
import tempfile

here = Path(__file__).resolve().parent
include = here.parents[2] / 'devices/redmi-k40/overlays/userland/src'
patch = (here / 'fd6-buffer-texture.patch').read_text()
fd = '\n'.join(x[1:] for x in patch.splitlines() if x.startswith('+'))
air = (here / 'air/air_metal.c').read_text()
driver = (include / 'alioth_metal.m').read_text()


def body(source, start):
    a = source.index('\n' + start) + 1
    return source[a:source.index('\n}', a) + 2]


# Selected dependences must be the two original objects before batch tracking.
assert 'if (linear_read)\n      src = linear_read;' in fd
assert 'if (linear_write)\n      dst = linear_write;' in fd
assert 'fd_batch_resource_read(batch, src);' in patch
assert 'fd_batch_resource_write(batch, dst);' in patch
assert 'GPU_LOCK_WRAP(buffer_texture);' in driver
where = driver[driver.index('if (alioth_buffer_blit_enabled'):driver.index('alioth_stat(ST_BLIT,')]
for text in ['mesa.buffer_texture && !b->options', 'b->size.depth == 1', '![buffer aliothIsMirror]',
             '[texture aliothPlainBlitTexture]', 'origin.z == 0',
             'b->sourceLevel) == 0', 'b->sourceSlice) == 0']:
    assert text in where, text

plain = body(driver, '- (BOOL)aliothPlainBlitTexture')
for text in ['_lazy', '_imported', '_parent', '_askedFormat', '_swizzled', '_shadowSurface', '_mirrorBytes']:
    assert text in plain, text

code = r'''
#include "alioth_host_buffer.h"
#include <assert.h>
#include <stdio.h>
#define GALLIUM_FREEDRENO 1
#define assert_dt
enum { PIPE_BUFFER=1, PIPE_TEXTURE_2D, PIPE_TEX_FILTER_NEAREST=0,
       PIPE_FORMAT_R8_UNORM=1, PIPE_FORMAT_R8G8_UNORM=2, PIPE_FORMAT_R8G8B8A8_UNORM=4,
       PIPE_FORMAT_B8G8R8A8_UNORM=5, TILE6_LINEAR=0, A6XX=6 };
struct pipe_resource { int screen, target, format; unsigned width0, height0, depth0,
                       array_size, nr_samples, nr_storage_samples; };
struct fd_resource {
    struct { pipe_resource b; } b;
    struct { unsigned tile_mode, ubwc, pitch0; struct {unsigned offset;} slices[1]; } layout;
    unsigned char *bo;
    unsigned valid_buffer_range, dirty;
};
struct fd_context {int screen, blit;};
struct pipe_context : fd_context {};
#define fd_context(p) (p)
#define fd_resource(p) ((struct fd_resource *)(p))
static bool is_a6xx(int n) {return n == 6;}
static unsigned fd_resource_offset(struct fd_resource *r,int,int){return r->layout.slices[0].offset;}
static unsigned capacity = 8192;
static unsigned fd_bo_size(unsigned char *) {return capacity;}
struct rectangle {unsigned x,y,w,h;};
struct side {pipe_resource *resource; int format; rectangle box;};
struct pipe_blit_info {side src,dst;int filter,mask;};
static void u_box_2d(unsigned x, unsigned y, unsigned w, unsigned h, struct rectangle *b){
    *b = {x,y,w,h};
}
static int util_format_get_mask(int) {return 15;}
static void util_range_add(pipe_resource *,unsigned *end,unsigned,unsigned last){*end=last;}
template<int N> constexpr int fd6_blit = N;
static int calls;
static bool accept = true;
static fd_resource buf, tex;
template<int N>
static bool handle_rgba_blit(fd_context *,pipe_blit_info *i,fd_resource *r,fd_resource *w){
    if (!accept) return false;
    assert((r == &buf && !w) || (!r && w == &buf));
    auto *src = fd_resource(i->src.resource), *dst = fd_resource(i->dst.resource);
    assert((r ? src : dst)->bo == buf.bo && (r ? dst : src) == &tex);
    const auto s=i->src.box, d=i->dst.box;
    assert(s.w==d.w && s.h==d.h && i->src.format==i->dst.format && i->src.format==tex.b.b.format);
    assert(!i->filter && !((r ? src : dst)->layout.tile_mode));
    unsigned bpp = tex.b.b.format == 5 ? 4 : tex.b.b.format;
    for(unsigned y=0;y<s.h;y++)
        memcpy(dst->bo + dst->layout.slices[0].offset + (d.y+y)*dst->layout.pitch0+d.x*bpp,
               src->bo + src->layout.slices[0].offset + (s.y+y)*src->layout.pitch0+s.x*bpp,s.w*bpp);
    ++calls; return true;
}
struct rwa_device {pipe_context *pipe;bool software;};
struct rwa_buffer {rwa_device *device;pipe_resource *res; bool xfer; size_t size;};
struct rwa_texture {rwa_device *device;pipe_resource *res;bool imported,swizzled,tile_only_samples;
                    unsigned base_level,base_layer,layers;int view_format;};
'''
code += body(fd, 'extern "C" bool\nfd6_hakios_buffer_texture')
code += '\n' + body(air, 'int\nrwa_buffer_texture(')
code += r'''
int main(){
    const char *key="metal_buffer_blit=";
    assert(!alioth_process_select("metal_nocopy=1", "Maps",key));
    assert(!alioth_process_select("xmetal_buffer_blit=1", "Maps",key));
    assert(!alioth_process_select("metal_buffer_blit=0", "Maps",key));
    assert(!alioth_process_select("metal_buffer_blit=Maps2", "Maps",key));
    assert(alioth_process_select("metal_buffer_blit=SpringBoard,Maps", "Maps",key));
    assert(alioth_process_select("metal_buffer_blit=1", "Maps",key));
    pipe_context ctx{6,6};
    rwa_device device{&ctx,false};
    unsigned char A[8192], B[8192], expected[8192];
    buf.bo=A; buf.b.b.target=PIPE_BUFFER; buf.b.b.width0=2048;
    buf.layout.slices[0].offset=256;
    tex.bo=B; tex.b.b.target=PIPE_TEXTURE_2D; tex.b.b.width0=300; tex.b.b.height0=6;
    rwa_buffer b{&device,&buf.b.b,true,2048};
    rwa_texture t{}; t.device=&device; t.res=&tex.b.b;t.layers=1;
    #define BLIT(up) rwa_buffer_texture(&b,&t,256,256,2,1,64,4,up)
    for(int fmt=1;fmt<=5;fmt++){
        if(fmt==3)continue;
        t.view_format=tex.b.b.format=fmt;
        const unsigned bpp = fmt==5 ? 4 : fmt;
        tex.layout.pitch0=320*bpp;
        for(unsigned i=0;i<sizeof A;i++)A[i]=i*37+i/256;
        memset(B,0xdd,sizeof B); memset(expected,0xdd,sizeof expected);
        for(unsigned y=0;y<4;y++)
            memcpy(expected+(1+y)*320*bpp+2*bpp,A+512+y*256,256);
        assert(rwa_buffer_texture(&b,&t,256,256,2,1,256/bpp,4,1));
        assert(!memcmp(expected,B,sizeof B));
        memcpy(expected,A,sizeof A);
        memset(A+512,0,1024);
        assert(rwa_buffer_texture(&b,&t,256,256,2,1,256/bpp,4,0));
        assert(!memcmp(expected,A,sizeof A) && buf.valid_buffer_range==1280);
    }
    #define REFUSE(item,val) do{auto save=(item);(item)=val;assert(!BLIT(1)&&!BLIT(0));(item)=save;}while(0)
    REFUSE(ctx.screen,7); REFUSE(ctx.blit,0); REFUSE(accept,false);
    REFUSE(device.software,true); REFUSE(buf.layout.tile_mode,1); REFUSE(buf.layout.ubwc,1);
    REFUSE(buf.layout.slices[0].offset,1); REFUSE(tex.bo,A); REFUSE(capacity,1535u);
    REFUSE(b.xfer,false); REFUSE(t.swizzled,true); REFUSE(t.imported,true);
    REFUSE(t.base_layer,1u); REFUSE(t.base_level,1u); REFUSE(t.layers,2u);
    REFUSE(t.tile_only_samples,true); REFUSE(tex.b.b.nr_samples,2u);
    REFUSE(tex.b.b.nr_storage_samples,2u); REFUSE(t.view_format,4); REFUSE(b.size,1279u);
    REFUSE(tex.b.b.width0,65u); REFUSE(tex.b.b.height0,4u);
    t.view_format=tex.b.b.format=17; assert(!BLIT(1)); t.view_format=tex.b.b.format=4;
    assert(!rwa_buffer_texture(&b,&t,SIZE_MAX-255,256,2,1,64,4,1));
    assert(!rwa_buffer_texture(&b,&t,257,256,2,1,64,4,1));
    assert(!rwa_buffer_texture(&b,&t,256,128,2,1,64,4,1));
    assert(!rwa_buffer_texture(&b,&t,256,256,SIZE_MAX,1,64,4,1));
    assert(!rwa_buffer_texture(&b,&t,256,256,2,1,SIZE_MAX,4,1));
    assert(!rwa_buffer_texture(&b,&t,256,256,2,1,0,4,1));
    assert(calls==8);
    puts("buffer-texture: four byte-exact round trips, preserved borders, all refusals before emission");
}
'''
with tempfile.TemporaryDirectory() as d:
    binary = str(Path(d)/'test')
    subprocess.run(shlex.split(os.getenv('CXX', 'c++')) +
                   ['-Wall', '-std=c++20', '-I'+str(include), '-x', 'c++', '-', '-o', binary],
                   input=code, text=True, check=True)
    subprocess.run([binary], check=True)
