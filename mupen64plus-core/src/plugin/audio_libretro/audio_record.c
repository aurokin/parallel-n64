#include "plugin/audio_libretro/audio_record.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { AUDIO_RECORD_VERSION = 1 };

static FILE* file;
static uint32_t frame;

static void put32(uint32_t value)
{
   const unsigned char bytes[4] = { (unsigned char)value, (unsigned char)(value >> 8),
      (unsigned char)(value >> 16), (unsigned char)(value >> 24) };
   fwrite(bytes, 1, sizeof(bytes), file);
}

void audio_record_open(const char* content, const char* system_directory, unsigned rate)
{
   const char* where = getenv("PARALLEL_N64_AUDIO_RECORD");
   char path[4096];
   int length;

   audio_record_close();
   if (!where || !*where)
      return;

   if (!strcmp(where, "enabled"))
      length = snprintf(path, sizeof(path), "%s/audio.n64audio", system_directory ? system_directory : ".");
   else
   {
      const char* name = content ? content : "content";
      const char* slash;
      const char* dot;

      while ((slash = strpbrk(name, "/\\#")) != NULL) /* "pack.zip#game.z64" too */
         name = slash + 1;
      dot    = strrchr(name, '.');
      length = snprintf(path, sizeof(path), "%s/%.*s.n64audio", where,
            (int)(dot ? (size_t)(dot - name) : strlen(name)), name);
   }
   if (length > 0 && (size_t)length < sizeof(path))
      file = fopen(path, "wb");
   if (!file)
   {
      fprintf(stderr, "audio-record: cannot write %s\n", path);
      return;
   }
   fprintf(stderr, "audio-record: %s\n", path);
   frame = 0;
   fwrite("N64AUDIO", 1, 8, file);
   put32(AUDIO_RECORD_VERSION);
   put32(rate);
}

void audio_record_close(void)
{
   if (file)
      fclose(file);
   file = NULL;
}

int audio_recording(void)
{
   return file != NULL;
}

void audio_record(char tag, uint32_t a, uint32_t b, const int16_t* samples, size_t pairs)
{
   size_t i;

   if (!file)
      return;
   put32((unsigned char)tag);
   put32(frame);
   put32(a);
   put32(b);
   if (samples)
      for (i = 0; i < pairs; i++)
         put32((uint16_t)samples[i * 2] | (uint32_t)(uint16_t)samples[i * 2 + 1] << 16);
   if (tag == 'F')
      frame++;
}
