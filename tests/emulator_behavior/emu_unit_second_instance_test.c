/* A copy of the core loaded beside the one on screen is told apart from the
 * core itself (libretro/second_instance.h). Taking the core for a copy would
 * refuse every game, so whatever is unknown must count as the core.
 *
 * The code under test is linked into this program, so the program's own file
 * stands for the core's library. */
#include "second_instance.h"
#undef NDEBUG
#include <assert.h>
#include <stdio.h>
#include <string.h>
#ifndef _WIN32
#include <unistd.h>
#endif

static const char *core_path;
static bool path_known, video_runs;

static bool environment(unsigned cmd, void *data)
{
   static const int video;
   if (cmd == RETRO_ENVIRONMENT_GET_HW_RENDER_INTERFACE)
   {
      *(const void**)data = video_runs ? &video : NULL;
      return video_runs;
   }
   if (cmd == RETRO_ENVIRONMENT_GET_LIBRETRO_PATH)
   {
      *(const char**)data = core_path;
      return path_known;
   }
   return false;
}

static bool second(const char *path, bool known, bool video)
{
   core_path = path;
   path_known = known;
   video_runs = video;
   return is_second_instance(environment);
}

int main(int argc, char **argv)
{
   const char *other = "second_instance_other_file";
   FILE *file = fopen(other, "wb");
   (void)argc;
   assert(file && fclose(file) == 0);

   /* The frontend names another file while its video runs: a copy. */
   assert(second(other, true, true));
   /* The first core loads before the video starts. */
   assert(!second(other, true, false));
   /* A game started from a menu that is drawn with Vulkan: same file. */
   assert(!second(argv[0], true, true));
#ifndef _WIN32
   {
      const char *link_name = "second_instance_link";
      unlink(link_name);
      assert(symlink(argv[0], link_name) == 0);
      assert(!second(link_name, true, true));
      unlink(link_name);
   }
#endif
   /* A frontend that cannot tell, or names a file that is not there. */
   assert(!second(other, false, true));
   assert(!second(NULL, true, true));
   assert(!second("second_instance_no_such_file", true, true));
   assert(!second(".", true, true));
   remove(other);
   return 0;
}
