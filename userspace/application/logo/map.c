/* map.c: see map.h.  Linear search: at most 512 entries, looked up once per picture. */
#include <string.h>
#include "map.h"

_Static_assert(sizeof(struct chan) * MAP_MAX <= 10240, "B_MAP");
int map_n;
int map_ready;
int (*map_wants)(unsigned int tsid, unsigned int sid);

void map_clear(void)
{
	memset(map_tab, 0, sizeof(struct chan) * MAP_MAX);
	map_n = 0;
	map_ready = 0;
}

int map_find(uint32_t id)
{
	int i;
	for (i = 0; i < map_n; i++) if (map_tab[i].id == id) return i;
	return -1;
}

int map_add(uint32_t id, uint32_t onid, uint32_t tsid, uint32_t sid)
{
	if (id == 0 || id > 0x7FFFFFFFu || onid > 0xFFFF || tsid > 0xFFFF || sid > 0xFFFF) return -1;
	if (map_find(id) >= 0) return 1;
	if (map_wants && !map_wants(tsid, sid)) return 1;
	if (map_n == MAP_MAX) return -1;
	map_tab[map_n].id = id;
	map_tab[map_n].onid = (uint16_t)onid;
	map_tab[map_n].tsid = (uint16_t)tsid;
	map_tab[map_n].sid = (uint16_t)sid;
	map_n++;
	return 0;
}
