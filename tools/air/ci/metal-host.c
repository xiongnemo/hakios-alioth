/* SPDX-License-Identifier: MIT */
/* Compile the same static validation and binding paths as the driver. */
#include "air_metal.c"
#include "freedreno/fdl/freedreno_layout.h"

static const char *
fd650_name(struct pipe_screen *screen)
{
   return "FD650";
}

static int
ssbo_offsets(void)
{
   struct pipe_screen screen = { .get_name = fd650_name };
   struct rwa_device d = { .screen = &screen, .ssbo_offset_align = 64 };
   struct rwa_buffer b = { .device = &d, .size = 87 * 4 };
   struct air_resource r = { .kind = AIR_RESOURCE_DEVICE_BUFFER, .write = true, .index = 2 };
   const uint8_t swizzle[] = { PIPE_SWIZZLE_X, PIPE_SWIZZLE_Y, PIPE_SWIZZLE_Z, PIPE_SWIZZLE_W };
   const uint64_t start = 0x1ffffffc0ull;
   unsigned refused = 0, invalid = 0, descriptors = 0;
   char why[256];

   device_switches(&d);
   /* metal.bounds.bytes writes one uint at offset 4*n. Check every low
    * bit in the gaps too. A6XX_TEX_CONST_2.STARTOFFSETTEXELS is [21:16]. */
   for (unsigned off = 0; off < b.size + 8; off++) {
      bool ok = !buffer_offset_ok(&d, &r, &b, off, "kernel", "out", why, sizeof(why));
      if (off % 4 || off > b.size) {
         invalid += ok;
      } else if (off < b.size) {
         refused += !ok;
         uint32_t desc[FDL6_TEX_CONST_DWORDS];
         fdl6_buffer_view_init(desc, PIPE_FORMAT_R32_UINT, swizzle, start + off, b.size - off);
         uint64_t base = (uint64_t)desc[5] << 32 | desc[4];
         unsigned first = (desc[2] >> 16) & 63;
         if ((base & 63) || base + first * 4 != start + off || desc[1] != (b.size - off) / 4)
            descriptors++;
      }
   }
   printf("ssbo: %u/87 refused, %u invalid accepted, %u wrong FDL addresses or sizes\n",
          refused, invalid, descriptors);
   return refused || invalid || descriptors;
}

int
main(void)
{
   return ssbo_offsets();
}
