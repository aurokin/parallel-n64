#ifndef _GNU_SOURCE
#define _GNU_SOURCE /* dladdr */
#endif
#include "second_instance.h"

#include <stddef.h>

#ifdef _WIN32
#include <windows.h>

static bool file_identity(const WCHAR *path, BY_HANDLE_FILE_INFORMATION *info)
{
   bool ok;
   HANDLE file = CreateFileW(path, 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
         OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
   if (file == INVALID_HANDLE_VALUE)
      return false;
   ok = GetFileInformationByHandle(file, info) != 0;
   CloseHandle(file);
   return ok;
}

static bool loaded_from_another_file(const char *path)
{
   static const char here;
   BY_HANDLE_FILE_INFORMATION named, own;
   WCHAR named_path[4096], own_path[4096];
   HMODULE module;
   DWORD length;

   if (!MultiByteToWideChar(CP_UTF8, 0, path, -1, named_path, 4096))
      return false;
   if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            (LPCWSTR)&here, &module))
      return false;
   length = GetModuleFileNameW(module, own_path, 4096);
   if (length == 0 || length >= 4096)
      return false;
   return file_identity(named_path, &named) && file_identity(own_path, &own)
      && (named.dwVolumeSerialNumber != own.dwVolumeSerialNumber
            || named.nFileIndexHigh != own.nFileIndexHigh
            || named.nFileIndexLow != own.nFileIndexLow);
}
#else
#include <dlfcn.h>
#include <sys/stat.h>

static bool loaded_from_another_file(const char *path)
{
   static const char here;
   struct stat named, own;
   Dl_info info;

   return dladdr(&here, &info) && info.dli_fname
      && stat(path, &named) == 0 && stat(info.dli_fname, &own) == 0
      && S_ISREG(named.st_mode) /* a frontend may name the folder */
      && (named.st_dev != own.st_dev || named.st_ino != own.st_ino);
}
#endif

bool is_second_instance(retro_environment_t environ_cb)
{
   const char *path = NULL;
   const void *video = NULL;

   return environ_cb(RETRO_ENVIRONMENT_GET_HW_RENDER_INTERFACE, &video) && video
      && environ_cb(RETRO_ENVIRONMENT_GET_LIBRETRO_PATH, &path) && path
      && loaded_from_another_file(path);
}
