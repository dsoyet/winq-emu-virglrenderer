/* SPDX-License-Identifier: MIT */

#ifndef VKR_MMCSS_H
#define VKR_MMCSS_H

#include <windows.h>

/* A registration must be reverted by the same worker before it exits. */
struct vkr_mmcss {
   HMODULE module;
   HANDLE task;
   BOOL (WINAPI *revert)(HANDLE);
};

static inline struct vkr_mmcss
vkr_mmcss_enter(void)
{
   struct vkr_mmcss state = { 0 };
   state.module = LoadLibraryExW(L"avrt.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
   if (state.module) {
      union {
         FARPROC proc;
         HANDLE (WINAPI *start)(LPCWSTR, LPDWORD);
         BOOL (WINAPI *revert)(HANDLE);
      } fn;
      fn.proc = GetProcAddress(state.module, "AvRevertMmThreadCharacteristics");
      state.revert = fn.revert;
      fn.proc = GetProcAddress(state.module, "AvSetMmThreadCharacteristicsW");
      if (fn.start && state.revert) {
         DWORD index = 0;
         state.task = fn.start(L"Pro Audio", &index);
      }
   }
   return state;
}

static inline void
vkr_mmcss_leave(struct vkr_mmcss state)
{
   if (state.task)
      state.revert(state.task);
   if (state.module)
      FreeLibrary(state.module);
}

#endif
