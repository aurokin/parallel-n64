/* Records a session's sound for tools/regression/compare_audio.py.
 *
 * Off unless PARALLEL_N64_AUDIO_RECORD is set: "enabled" writes
 * audio.n64audio in the frontend's system directory, which the scenario
 * runner keeps per bundle; any other value names a directory, and the file
 * is called after the content. The recorder is frontend-side only: it reads
 * nothing of the machine but its arguments and writes no machine state.
 *
 * The file is "N64AUDIO", a 32-bit version, the 32-bit rate the frontend is
 * told, then records. All numbers are little-endian. A record is a 32-bit
 * tag character, the frame (retro_run calls ended before it), two values, and
 * for G and O the samples as signed 16-bit left, right pairs:
 *
 *   R  rate in Hz, bits             the DAC's format from here on
 *   G  sample pairs, RDRAM offset   what the AI handed over, unresampled
 *   I  sample pairs, 0              idle output added while no buffer played
 *   O  sample pairs, 0              what the frontend received
 *   F  AI busy, 0                   the end of a frame
 *   L  0, 0                         a state was loaded */
#ifndef M64P_PLUGIN_AUDIO_RECORD_H
#define M64P_PLUGIN_AUDIO_RECORD_H

#include <stddef.h>
#include <stdint.h>

/* `content` is the content's path, `system_directory` may be NULL. */
void audio_record_open(const char* content, const char* system_directory, unsigned rate);
void audio_record_close(void);
int audio_recording(void);
/* `samples` holds `pairs` sample pairs, or is NULL for a record without them. */
void audio_record(char tag, uint32_t a, uint32_t b, const int16_t* samples, size_t pairs);

#endif
