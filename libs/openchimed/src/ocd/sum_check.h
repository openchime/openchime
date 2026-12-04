/* openchimed --sum-check: sumkit against its references, its quantisation measured, its speed timed (SUMKIT.md §6). A switch of the daemon's
 * binary, as the other converters and checks are (main.c). */
#ifndef OCD_SUM_CHECK_H
#define OCD_SUM_CHECK_H

/* argv[0] is "--sum-check"; argv[1] the subcommand. Returns the exit status. */
int ocd_sum_check_cli(int argc, char **argv);

#endif
