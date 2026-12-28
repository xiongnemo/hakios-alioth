#!/usr/bin/env python3
"""Check the imported buffer's ownership and rollback without a GPU or SDK."""
from pathlib import Path
import os
import shlex
import subprocess
import tempfile

here = Path(__file__).resolve().parent
air = (here / 'air/air_metal.c').read_text()
drm = (here.parent / 'hakios-drm/hakios.drm.c').read_text()
patch = (here / 'fd-host-buffer.patch').read_text()
fd = '\n'.join(line[1:] for line in patch.splitlines() if line.startswith('+'))


def body(source, start):
    a = source.index('\n' + start) + 1
    b = source.index('\n}', a) + 2
    return source[a:b]


code = r'''
#include <assert.h>
#include "alioth_host_buffer.h"
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <stdio.h>

enum { PIPE_BUFFER=1, PIPE_FORMAT_R8_UNORM, PIPE_USAGE_STAGING };
enum { PIPE_BIND_INDEX_BUFFER=1, PIPE_BIND_SHADER_BUFFER=2,
       PIPE_BIND_CONSTANT_BUFFER=4, PIPE_BIND_SHARED=8 };
struct pipe_resource {
   unsigned target, format, width0, height0, depth0, array_size, bind, usage;
   unsigned last_level, nr_samples, nr_storage_samples;
};
struct pipe_screen {
   struct pipe_resource *(*resource_from_user_memory)(struct pipe_screen *,
                                                      const struct pipe_resource *, void *);
   void *dev;
};
struct rwa_device { struct pipe_screen *screen; void *pipe; bool software; unsigned lean_gen; };
struct fd_bo { uint64_t iova; };
struct fd_resource {
   struct { struct pipe_resource b; bool is_shared; } b;
   struct fd_bo *bo;
   unsigned internal_format, layout, valid_buffer_range;
   bool valid;
};

static unsigned connection=1, fault, pins, releases, resources, waits, unmaps;
static unsigned char memory[32768 + 16383], mirror[32768];
#define pages (*(unsigned char (*)[32768])(((uintptr_t)memory + 16383) & ~(uintptr_t)16383))
static int call(unsigned sel, void *data, size_t len) {
   uint64_t *words = data;
   assert(sel==0x7c && len==24 && words[0]==(uintptr_t)pages && words[1]==32768 && !words[2]);
   if (fault==1) return EINVAL;
   if (fault==2) return 0;
   ++pins;
   words[2] = 73;
   return 0;
}
static struct fd_resource *alloc_resource_struct(struct pipe_screen *s,
                                                  const struct pipe_resource *p) {
   (void)s;
   struct fd_resource *r=calloc(1, sizeof(*r));
   assert(r);
   ++resources;
   r->b.b = *p;
   return r;
}
static struct fd_bo *fd_bo_from_handle(void *dev, uint32_t h, uint32_t n) {
   assert(dev==pages && h==73 && n==sizeof pages);
   if (fault==3) { ++releases; return NULL; }
   static struct fd_bo b;
   b.iova = fault==4 ? 0 : 8192;
   return &b;
}
#define fd_screen(s) (s)
#define fd_resource_set_bo(r,p) ((r)->bo=(p))
#define fd_resource_layout_init(p) ((void)(p))
#define fdl_layout_buffer(l,n) (*(l)=(n))
#define tc_buffer_disable_cpu_storage(p) ((void)(p))
#define util_range_add(p,r,i,n) (*(r)=(n))
static void fd_resource_destroy(struct pipe_screen *s, struct pipe_resource *p) {
   (void)s;
   if (((struct fd_resource *)p)->bo) ++releases;
   --resources;
   free(p);
}
static void pipe_resource_reference(struct pipe_resource **p, void *v) {
   assert(!v);
   fd_resource_destroy(NULL,*p);
   *p=NULL;
}
static void pipe_buffer_unmap(void *pipe, void *xfer) {
   (void)pipe;
   assert(xfer==mirror);
   ++unmaps;
}
#define argbuf_scrub(a,b,c,d) ((void)0)
#define argbuf_forget_all(b) ((void)0)
#define say(p,n,...) snprintf(p,n,__VA_ARGS__)
''' + '\n'.join([
    body(drm, '#define HAKIOS_GPU_HOST '),
    body(fd, 'static struct pipe_resource *\nfd_resource_from_user_memory('),
    body(air, 'struct rwa_buffer {') + ';',
]) + r'''
static int rwa_finish(struct rwa_device *d, char *why, size_t n) {
   (void)d; (void)why; (void)n;
   ++waits;
   return fault==5 ? -1 : 0;
}
static struct rwa_buffer *rwa_buffer_create(struct rwa_device *d, size_t n, char *why, size_t len) {
   (void)why; (void)len;
   assert(n==sizeof pages);
   if (fault==6) return NULL;
   struct rwa_buffer *fresh=calloc(1,sizeof(*fresh));
   struct pipe_resource tmp={0};
   fresh->device=d;
   fresh->res=&alloc_resource_struct(d->screen,&tmp)->b.b;
   fresh->map=mirror;
   fresh->xfer=(void *)mirror;
   return fresh;
}
''' + '\n'.join([
    body(air, 'struct rwa_buffer *\nrwa_buffer_host('),
    body(air, 'int\nrwa_buffer_demote('),
    body(air, 'void *\nrwa_buffer_map('),
    body(air, 'void\nrwa_buffer_destroy('),
]) + r'''
int main(void) {
   assert(!alioth_host_select(NULL,"SpringBoard"));
   assert(!alioth_host_select("metal_nocopy=1",NULL));
   assert(!alioth_host_select("foo=metal_nocopy=1 metal_nocopy_tex=1","SpringBoard"));
   assert(!alioth_host_select("metal_nocopy=0","SpringBoard"));
   assert(!alioth_host_select("metal_nocopy=11","SpringBoard"));
   assert(!alioth_host_select("metal_nocopy=SpringBoardX,XSpringBoard","SpringBoard"));
   assert(alioth_host_select("foo=1 metal_nocopy=1 bar=2","SpringBoard"));
   assert(alioth_host_select("foo=1 metal_nocopy=Notes,SpringBoard,Other bar=2","SpringBoard"));
   assert(!alioth_host_select("metal_nocopy=SpringBoard","springboard"));
   struct alioth_host_range m = {.address=0x10000,.bytes=0x4000};
   struct alioth_host_range a = {.next=&m,.address=0x14000,.bytes=0x8000,.direct=true};
   assert(alioth_host_conflicts(&a,NULL,0x10000,0x4000)==ALIOTH_HOST_MIRROR);
   assert(alioth_host_conflicts(&a,NULL,0x14000,0x4000)==ALIOTH_HOST_DIRECT);
   assert(alioth_host_conflicts(&a,NULL,0x12000,0x4000)==(ALIOTH_HOST_DIRECT|ALIOTH_HOST_MIRROR));
   assert(!alioth_host_conflicts(&a,NULL,0x1c000,0x4000));
   assert(!alioth_host_conflicts(&a,NULL,0xc000,0x4000));
   assert(alioth_host_can_demote(&a,&a));
   assert(!alioth_host_can_demote(&a,&m));
   a.active=2;
   assert(!alioth_host_can_demote(&a,&a));
   a.active=0;
   m.bytes++;
   assert(!alioth_host_can_demote(&a,&a));
   struct pipe_screen s={fd_resource_from_user_memory,pages};
   struct rwa_device d={.screen=&s};
   char msg[200];
#define HOST(p,n) rwa_buffer_host(&d,p,n,msg,sizeof msg)
   assert(!HOST(NULL,sizeof pages) && !HOST(pages,0) && !HOST(pages+1,16384));
   assert(!HOST(pages,16383) && !HOST(pages,UINT64_C(1)<<32));
   assert(!HOST((void *)(UINTPTR_MAX-16383),16384));
   d.software=true;
   assert(!HOST(pages,sizeof pages));
   d.software=false;
   assert(!pins && !resources);
   for (fault=1;fault<=4;++fault) {
      assert(!HOST(pages,sizeof pages));
      assert(pins==releases && !resources);
   }
   fault=0;
   struct rwa_buffer *b=HOST(pages,sizeof pages);
   assert(b && rwa_buffer_map(b)==pages && !b->xfer);
   struct fd_resource *r=(void *)b->res;
   assert(r->valid && r->b.is_shared && r->valid_buffer_range==sizeof pages && r->layout==sizeof pages);
   rwa_buffer_destroy(b);
   assert(!unmaps && !resources && pins==releases);
   b=HOST(pages,sizeof pages);
   b->listed=true;
   b->next_encoded=b;
   b->encodings=(void *)pages;
   pages[0]=53;
   mirror[0]=47;
   struct pipe_resource *old=b->res;
   unsigned gen=d.lean_gen;
   for (fault=5;fault<=6;++fault) {
      assert(rwa_buffer_demote(b,msg,sizeof msg)==-1 && b->res==old && rwa_buffer_map(b)==pages);
      assert(d.lean_gen==gen && pins==releases+1);
   }
   fault=0;
   assert(!rwa_buffer_demote(b,msg,sizeof msg));
   assert(pins==releases && resources==1 && d.lean_gen==gen+1 && !unmaps);
   assert(rwa_buffer_map(b)==mirror && mirror[0]==47 && pages[0]==53);
   assert(b->listed && b->next_encoded==b && (void *)b->encodings==pages);
   assert(!rwa_buffer_demote(b,msg,sizeof msg) && waits==3);
   rwa_buffer_destroy(b);
   assert(!resources && unmaps==1 && pins==releases);
   puts("host buffer import, rollback, demotion and release: PASS");
}
'''
with tempfile.TemporaryDirectory() as tmp:
    test = Path(tmp) / 'host-buf'
    src = here.parents[2] / "devices/redmi-k40/overlays/userland/src"
    subprocess.run(shlex.split(os.environ.get("CC", "cc")) +
                   ["-I", str(src), "-std=c11", "-O0", "-fno-strict-aliasing", "-Wall", "-Wextra",
                    "-Werror", "-x", "c", "-", "-o", str(test)],
                   input=code, text=True, check=True)
    subprocess.run([str(test)], check=True)
