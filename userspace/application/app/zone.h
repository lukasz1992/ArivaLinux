/* zone.h: the time zones of res/zones.txt (the system's database, tools/mkzones.py) and the one in use */
#ifndef APPLICATION_ZONE_H
#define APPLICATION_ZONE_H

void zone_load(const char *res_dir);
void zone_apply(void);				/* TZ from the settings; Europe/Warsaw if none was chosen */
const char *zone_name(int i);			/* "Region/City" */
int zone_current(void);
void zone_choose(int i);			/* kept in the settings, and applied */

int zone_regions(void);
const char *zone_region(int r);			/* "Europe" */
int zone_first(int r, int *count);		/* the zones of a region follow one another */

#endif
