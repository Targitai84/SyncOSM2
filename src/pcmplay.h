#ifndef PCMPLAY_H
#define PCMPLAY_H
/* Playing a voice prompt (mp3 or wav) ourselves, on a chosen audio device
 * of the head unit ("/dev/snd/pcmC1D1p"): Qt can only use audio:default.
 * mp3: minimp3 (minimp3.h, CC0); output: libasound of QNX, loaded with dlopen.
 * Blocking: returns when the sound has been played (or failed).
 *   0 ok; <0 error, the reason in err. On the PC: decodes, plays nothing (-10). */
#include <stddef.h>

int pcm_play_file(const char *file, const char *device, int volume_pct, char *err, size_t errcap);

/* stop the sound being played now (from another thread); the next
 * pcm_play_file() plays normally */
void pcm_play_abort(void);

#endif
