/* player.h: aliplayerd's socket (userspace/aliplay/daemon/proto.h) */
#ifndef APPLICATION_PLAYER_H
#define APPLICATION_PLAYER_H

struct player_status {
	int pos, dur;			/* seconds of the file being played; dur 0: not known */
	int paused;
	int ended;			/* the file has played to its end, or could not be played; a stream: it could not */
	int finished;			/* a stream has played to its end */
};

/* reserve: ms of the stream to collect before it runs (0: a dish) */
void player_live(unsigned int vpid, unsigned int apid, unsigned int pmt, int passthrough, int reserve);
void player_file(const char *path, int passthrough);
int player_is_audio(const char *path);		/* sound only (MP3, WAV) */
int player_video_fps(void);			/* of what plays (/tmp/video.fps); 0: not known */
/* what comes through fd (TS, MP3, AAC: userspace/fetch); fd2: the sound of fragmented MP4 that comes apart from its
 * picture, else -1.  Both are taken */
void player_stream(int fd, int fd2, int video, int passthrough);
void player_pause(int paused);
void player_seek(int seconds, int relative);
void player_stop(void);
void player_volume(int level, int mute);
void player_poll(void);		/* replies and events must be read, or the daemon drops the client */
int player_pos_ms(void);			/* where the stream being played is; -1: not known */
int player_streaming(void);			/* what plays, or was started last, is a stream */
int player_lost(void);			/* the channel stopped, as the daemon ended: play it again */
int player_is_live(void);		/* neither a file nor a stream was given to it last */
const struct player_status *player_status(void);

#endif
