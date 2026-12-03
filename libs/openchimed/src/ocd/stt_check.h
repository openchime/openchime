/* openchimed --stt-check: the recognizer against its references, and timed (STTKIT.md §8). A switch of the daemon's
 * binary, as the other converters and checks are (main.c). */
#ifndef OCD_STT_CHECK_H
#define OCD_STT_CHECK_H

/* argv[0] is "--stt-check"; argv[1] the subcommand. Returns the exit status. */
int ocd_stt_check_cli(int argc, char **argv);

#endif
