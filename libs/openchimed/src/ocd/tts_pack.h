/* openchimed --tts-pack: the read-aloud data tool: building ttskit's data files and saying words with them (TTSKIT.md §8). A switch of the daemon's
 * binary, as the other converters and checks are (main.c). */
#ifndef OCD_TTS_PACK_H
#define OCD_TTS_PACK_H

/* argv[0] is "--tts-pack"; argv[1] the subcommand. Returns the exit status. */
int ocd_tts_pack_cli(int argc, char **argv);

#endif
