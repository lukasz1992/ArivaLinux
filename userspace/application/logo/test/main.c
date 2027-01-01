/* main.c: the logo code on the PC: -f FILE.ts -d DIR -l LIMIT_KB.  Exit: 0 every pictured service has a file (a full
 * round was seen), 3 something is missing, 1 an error. */
#include <getopt.h>
#include <stdio.h>
#include <stdlib.h>
#include "../carousel.h"
#include "../fetch.h"
#include "../map.h"
#include "../ts.h"

extern unsigned n_pes, n_pre, n_noname, n_unmapped, n_seen, n_written, n_small, n_same, n_have, n_over, n_bad, n_dup, n_io, n_empty;

static int even(unsigned int tsid, unsigned int sid)
{
	return (void)tsid, !(sid & 1);
}

int main(int argc, char **argv)
{
	static const char *const why[] = { "end of file", "round complete", "nothing to do" };
	const char *dir = NULL, *file = NULL;
	unsigned long limit = 192;
	uint8_t buf[188 * 21];
	int opt, state, rc;
	size_t n;
	FILE *f;

	while ((opt = getopt(argc, argv, "d:l:t:f:e")) != -1)
		if (opt == 'd')
			dir = optarg;
		else if (opt == 'l')
			limit = strtoul(optarg, NULL, 10);
		else if (opt == 'f')
			file = optarg;
		else if (opt == 'e')		/* a channel list with the even services only */
			map_wants = even;
		else if (opt != 't')
			return 1;
	if (!dir || !file || !(f = fopen(file, "rb")) || lf_take() || lf_begin(dir, limit * 1024))
		return 1;
	while ((state = lf_state()) == LF_MORE && (n = fread(buf, 1, sizeof(buf), f)))
		ts_push(buf, n);
	fclose(f);
	if (state == LF_MORE) {
		ts_flush();
		state = lf_state();
	}
	rc = lf_end(state);
	printf("map: %d channels with an address (%u rows on leaf pages, %u overflow, %u without address)\n", map_n,
	       carousel_stat.records, carousel_stat.overflow, carousel_stat.noaddr);
	printf("end: %s; map %d; pictures %u (before map %u, no channel name %u, unmapped %u, bad %u, empty %u); "
	       "seen %u, written full %u, written 80x60 %u, same %u, already full %u, duplicate service %u, over limit %u, io errors %u; "
	       "bytes %lu of limit %lu\n",
	       why[state], map_n, n_pes, n_pre, n_noname, n_unmapped, n_bad, n_empty, n_seen, n_written, n_small, n_same, n_have,
	       n_dup, n_over, n_io, lf_used(), limit * 1024);
	rc = rc ? 3 : 0;
	printf("exit %d\nready_after_pes %u\n", rc, n_pre);
	for (opt = 0; opt < map_n; opt++)
		printf("map %u %u %u %u\n", map_tab[opt].id, map_tab[opt].onid, map_tab[opt].tsid, map_tab[opt].sid);
	lf_give();
	return rc;
}
