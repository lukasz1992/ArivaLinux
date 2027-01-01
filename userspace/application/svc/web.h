/* web.h: the lists of what can be played from the network: internet radio stations and an M3U playlist (the Rakuten TV
 * channels are in rakuten.h) */
#ifndef APPLICATION_WEB_H
#define APPLICATION_WEB_H

#include <stddef.h>

#define STATIONS	64
struct station { char name[64], url[256]; };
int stations_load(const char *file, const char *preset, struct station *s, int max);	/* no file: preset */
int stations_save(const char *file, const struct station *s, int n);

#define M3U_MAX		600
struct m3u_entry { char name[64]; long at; };		/* at: where its address stands in the file */
int m3u_load(const char *file, struct m3u_entry *e, int max);
int m3u_url(const char *file, long at, char *url, size_t n);

#endif
