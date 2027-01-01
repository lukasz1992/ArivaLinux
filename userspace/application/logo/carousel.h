/* carousel.h: the DSM-CC object carousel of the PID 4160 that carries pds.tgz (a gzip of a tar of channels.sqlite).
 * Sections in -> the module is reassembled -> BIOP file -> gunzip -> tar -> leaf pages -> map.  Nothing whole is
 * kept: the inflate output goes page by page (4096 bytes) into map_add(). */
#ifndef CAROUSEL_H
#define CAROUSEL_H
#include <stddef.h>
#include <stdint.h>
/* one private section of PID 4160 (CRC already checked); map_ready becomes 1 when the database has been read */
void carousel_section(const uint8_t *s, size_t n);
void carousel_reset(void);		/* a new run */
/* statistics of the last database read, for the report */
struct db_stat { unsigned pages, leaves, records, addresses, overflow, noaddr, badaddr; };
extern struct db_stat carousel_stat;
#endif
