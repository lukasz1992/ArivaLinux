/* proto.h: aliplayerd's socket and its line protocol (shared by the daemon and the aliplay client).
   Requests, one line each:  open PATH [vpid=P] [apid=P] [audio=pcm|raw] | live N [vpid=P] [apid=P] [audio=pcm|raw] [reserve=MS] | play | pause | stop | seek T | status | info | mute [on|off] | volume [N|+[N]|-[N]] | help
     open:    the file's format is found from its content: MPEG-TS (188, 192 = M2TS, 204 byte packets), MP4 / MOV (H.264 with
              AAC, AC-3, E-AC-3 or MP3; also fragmented, then without seek), MPEG-1 / 2 program stream (.mpg, .vob), MP3 and WAV (PCM) - the last two
              are sound only: give apid=auto and leave vpid out.
              vpid= / apid=: 0 (the default) no such stream, auto the programme's first video / audio stream, or a
              PID (decimal or 0x hex); at least one must be given.  Only a video PID: no sound; only an audio PID:
              no picture.  "ok open PATH vpid=V apid=A"; "play" starts it and answers "ok play vpid=N apid=N" with the PIDs auto came to.  open and live replace the source playing: it is stopped first (a file closes the tuner, live closes the file).
     open -:  the stream is read from a descriptor sent with the line (SCM_RIGHTS): TS, MPEG audio, AAC (ADTS) or
              fragmented MP4.  Fragmented MP4 as two streams (DASH, HLS with its own audio rendition): send two
              descriptors in one message, one track in each, both fed at the same time.
     live:    the stream of tuner 0, tuned by another program; vpid= / apid= as for open (none given: refused).
              The PIDs are looked up in the programmes' PMTs (it gives the stream types).  "play" starts it; no pause.
              reserve=MS (0..3000, default 0): the stream comes over the network: that much of its sound is collected
              before the clock starts, and again whenever it ran dry.
     audio=   pcm (the default): the player decodes the sound.  raw: AC-3 (48 kHz) and DTS (core, 48 kHz, 512 / 1024 / 2048
              samples a frame) go to the HDMI receiver as they are, IEC 61937 on the bypass device; DTS is only played this
              way (no decoder), E-AC-3 and the other codecs are decoded as with pcm.  The receiver has to support the format.
     seek:    seek T goes to T seconds from the start of the file, seek +T / seek -T steps from where it is (T may have
              a fraction: 90, +30, -10.5).  Only for a file ("err seek: ..." for the tuner or no source); playing resumes from
              the new place, also from a pause.  The new place is the first key frame (sound frame) at or after T
              (TS) or the last one before it (MP4); "ok seek T" repeats the target, status shows where it got.
              The picture of the old place stays until the first one of the new place is ready.
     pause:   the picture stays and the sound stops with it (state=paused); "play" resumes, "stop" ends the source.
     mute:    the sound card's switch ("ok mute on|off"); no argument: the state.  Kept across sources and stop.
     volume:  the level 0..100 ("ok volume N"): N sets it, +/- steps it (default 5, clamped); no argument: the level.
   status:  "ok state=idle|open|playing|stopping|paused [pos=S.mmm [dur=S.mmm]] [vpid=N apid=N] file=PATH" - pos and dur (seconds) while a
            file plays; dur only when known (a recording in progress grows).
   Replies: zero or more "+ ..." lines, then one  ok ...  |  err ...  line that ends the reply.
   Asynchronous events are lines that start with "event " and go to every client connected (a client that does not
   read them is dropped):
     event end PATH rc=N [err TEXT]   the source ended (rc 0: played to its end or stopped)
     event info video KEY=VALUE...    the source's video format; sent when the first sequence header / SPS the
                                      decoder takes is parsed, and again whenever what it reports changes
     event info audio KEY=VALUE...    the audio format, at the first frame played and on a change
     event info kernel KEY=VALUE...   the decoder resources taken for the source, once they are allocated
   A value never holds a space; a key whose value is not known is left out (or says "unknown").  The keys:
     video:  codec=h264|mpeg2|mpeg1 w= h= (displayed: H.264 after the cropping) coded_w= coded_h= (the decoded
             frame) fps=25.000 (only when signalled) fps_src=vui|code|none (H.264 VUI timing_info, MPEG
             frame_rate_code) scan=progressive|interlaced|mbaff aspect=16:9|4:3|sarN:M|N:M|unknown [sar=N:M]
             [cp= tc= mc=] (colour description, the ISO/IEC 23091-2 code points) [range=limited|full]
             [kbps_max=] (declared: H.264 HRD bit_rate, MPEG bit_rate_value) [profile=] [level=]
     audio:  codec=mp2|mp3|ac3|eac3|aac|dts|pcm rate= ch= (channels coded, the LFE counted) [kbps=] (from the frame header;
             not for AAC) [profile=layer2|lc|he|hev2] [lang=] (ISO 639 from the PMT)
     kernel: frames= frame_bytes= vbv_bytes= vbv_ring_bytes= ts_ring_bytes= au_records= sc_records= pool_bytes=
             (pool_bytes = frames x frame_bytes + vbv_bytes + ts_ring_bytes, see sinks/video/vmem.c; sent when the picture size is known and again when it changes)
   info:  the lines last sent for the source being played, "+ info video ...", "+ info audio ...",
          "+ info kernel ...", then "ok info"; "ok info (none)" when nothing is known (no source, or it ended). */
#ifndef ALIPLAY_DAEMON_PROTO_H
#define ALIPLAY_DAEMON_PROTO_H

#ifndef ALIPLAY_SOCK
#define ALIPLAY_SOCK "/run/aliplayerd.sock"	/* the UNIX socket (override with -D on the build line) */
#endif
#define ALIPLAY_LINE_MAX 512			/* longest request or reply line, with the newline */

#endif
