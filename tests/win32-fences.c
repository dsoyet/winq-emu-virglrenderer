/* SPDX-License-Identifier: MIT
 * UCRT64, from the source directory after building into ../vr-build
 * gcc -std=c11 -Wall -Wextra -Isrc -I../vr-build/src tests/win32-fences.c -L../vr-build/src -lvirglrenderer -o ../vr-build/src/win32-fences.exe
 * Run in the build's src directory with runtime DLLs on PATH.
 */
#include <windows.h>
#include <stdio.h>
#include "virglrenderer.h"

enum { venus = 4, contexts = 100, batch = 64 };
static unsigned retired, bad;

static void
on_fence(void *cookie, uint32_t ctx, uint32_t ring, uint64_t id)
{
   if (cookie != &retired || ctx != 1 || ring || id != ++retired)
      bad++;
}

int
main(void)
{
   struct virgl_renderer_callbacks cb = {
      .version = 3,
      .write_context_fence = on_fence,
   };
   int flags = VIRGL_RENDERER_NO_VIRGL | VIRGL_RENDERER_VENUS |
               VIRGL_RENDERER_RENDER_SERVER;
   if (virgl_renderer_init(&retired, flags, &cb))
      return 1;
   unsigned submitted = 0;
   for (int i = 0; i < contexts; i++) {
      if (virgl_renderer_context_create_with_flags(1, venus, 4, "test"))
         return 2;
      for (int j = 0; j < batch; j++) {
         if (virgl_renderer_context_create_fence(1, 0, 0, ++submitted))
            return 3;
      }
      /* Destroy without polling, then immediately reuse the same ID. */
      virgl_renderer_context_destroy(1);
      if ((i + 1) % 10 == 0) {
         DWORD handles;
         if (!GetProcessHandleCount(GetCurrentProcess(), &handles))
            return 4;
         printf("contexts=%d submitted=%u retired=%u invalid=%u handles=%lu\n",
                i + 1, submitted, retired, bad, handles);
         fflush(stdout);
         virgl_renderer_reset();
      }
   }
   virgl_renderer_cleanup(&retired);
   return bad || submitted != retired;
}
