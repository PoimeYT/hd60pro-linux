/* SPDX-License-Identifier: GPL-2.0-or-later */
/* hd60pro: userspace (VFIO) driver and diagnostics for the Elgato HD60 Pro. */
#include <errno.h>
#include <getopt.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "mst3367.h"
#include "mz0380.h"
#include "stream.h"
#include "v4l2out.h"
#include "it6612.h"

#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>

static volatile sig_atomic_t stop_requested;

static void on_signal(int sig)
{
	stop_requested = 1;
}

/*
 * Every command that leaves the card doing something (capturing, driving
 * HDMI OUT) must get the chance to stop it and undo what it set up, so the
 * usual ways of ending a process only request a stop. SIGPIPE is ignored:
 * the audio FIFO's reader (PipeWire) going away must not kill the driver.
 */
static void install_signals(void)
{
	struct sigaction sa = { .sa_handler = on_signal };
	sigemptyset(&sa.sa_mask);
	sigaction(SIGINT, &sa, NULL);
	sigaction(SIGTERM, &sa, NULL);
	sigaction(SIGHUP, &sa, NULL);
	sigaction(SIGQUIT, &sa, NULL);
	signal(SIGPIPE, SIG_IGN);
}

/*
 * "service" mode: the driver runs as a system service from boot to shutdown
 * (so the card is never closed while the machine is up) with no user session.
 * Its status file and the audio FIFO then live in the service's runtime
 * directory (/run/hd60pro), and "hd60pro audio-bridge", running in the user's
 * session, connects that FIFO to PipeWire. In "run" mode both live in the
 * user's $XDG_RUNTIME_DIR and the driver loads the PipeWire module itself.
 */
static bool service_mode;

#define SERVICE_RUNDIR "/run/hd60pro"
#define AUDIO_FIFO "hd60pro-audio"

/* Directory for the status file and the audio FIFO, or NULL when there is none. */
static const char *rundir(void)
{
	const char *d = service_mode ? getenv("RUNTIME_DIRECTORY") : getenv("XDG_RUNTIME_DIR");
	if (service_mode && (!d || !d[0]))
		d = SERVICE_RUNDIR;
	/* The path ends up in a pactl command line: refuse anything a shell would interpret. */
	if (!d || d[0] != '/' || strpbrk(d, " \t\n'\"\\$`;&|<>()") || strlen(d) > 200)
		return NULL;
	return d;
}

struct run_ctx {
	struct v4l2out out;
	unsigned stride;
	unsigned frames, audio;
	FILE *pcm;
	int pipe_fd;		/* PipeWire pipe-source FIFO, -1 when unused */
	char pipe_module[32];	/* pactl module index to unload */
	char pipe_path[256];	/* the FIFO PipeWire reads from */
	double pipe_retry;	/* service mode: when to try opening the FIFO again */
};

static double mono_s(void);
static void audio_fifo_try_open(struct run_ctx *r);

static void audio_pipe_close(struct run_ctx *r);

static void on_run_frame(const struct frame *f, void *arg)
{
	struct run_ctx *r = arg;
	if (f->kind == FRAME_VIDEO) {
		v4l2out_write_i420(&r->out, f->data, r->stride);
		r->frames++;
	} else if (f->kind == FRAME_AUDIO) {
		r->audio++;
		if (r->pcm)
			fwrite(f->data, 1, f->len, r->pcm);
		if (service_mode && r->pipe_fd < 0)
			audio_fifo_try_open(r);
		if (r->pipe_fd >= 0 && write(r->pipe_fd, f->data, f->len) < 0 && errno != EAGAIN && errno != EINTR) {
			close(r->pipe_fd);
			r->pipe_fd = -1;
			if (service_mode) {
				/* Nobody is listening (logged out, PipeWire restarted): try again later. */
				r->pipe_retry = mono_s() + 1;
			} else {
				/* The reader is gone (PipeWire restarted): stop instead of failing 47 times a second. */
				fprintf(stderr, "audio: pipe to PipeWire closed (%s), audio export stopped\n", strerror(errno));
			}
		}
	}
}

/*
 * Signal monitor thread: input detection, receiver CSC and the HDMI OUT state
 * machine, like the Windows driver's analysis thread. Publishes the current
 * mode; the streaming loop restarts capture when it changes.
 */
struct monitor {
	struct mz_dev *m;
	struct it6612 tx;
	bool tx_ok;		/* transmitter found; HDMI OUT is driven */
	pthread_mutex_t lock;
	const char *tx_name;	/* HDMI OUT state for the status file (static string) */
	unsigned seq;		/* bumped on every detection result */
	int got;
	struct video_mode mode;
};

static double mono_s(void);

static void *monitor_main(void *arg)
{
	struct monitor *mon = arg;
	const char *tx_state = NULL;
	enum colorspace cs = (enum colorspace)-1;
	while (!stop_requested && !mon->m->dead) {
		struct video_mode v;
		int got = mst3367_detect(mon->m, &v);
		if (got == 1) {
			if (v.cs != cs) {
				mst3367_setup_csc(mon->m, v.cs);
				cs = v.cs;
			}
			mon->tx.tv_mode = it6612_tv_mode(v.width, v.height, v.fps);
		} else {
			cs = (enum colorspace)-1;
		}
		if (mon->tx_ok) {
			double t0 = mono_s();
			int before = *(int32_t *)&mon->tx.st[4];
			it6612_timer(&mon->tx, got == 1 ? &v : NULL, got == 1);
			double ms = (mono_s() - t0) * 1000;
			if (mon->m->verbose && ms > 20)
				printf("monitor: slow HDMI-out tick %.0f ms (state %d -> %d, vic %u/%u)\n", ms, before,
				       *(int32_t *)&mon->tx.st[4], mon->tx.st[0], mon->tx.st[0xc]);
			if (tx_state != it6612_state_name(&mon->tx)) {
				tx_state = it6612_state_name(&mon->tx);
				printf("HDMI out: %s\n", tx_state);
				fflush(stdout);
			}
		}
		pthread_mutex_lock(&mon->lock);
		mon->tx_name = mon->tx_ok ? tx_state : "not available";
		pthread_mutex_unlock(&mon->lock);
		pthread_mutex_lock(&mon->lock);
		mon->got = got;
		mon->mode = v;
		mon->seq++;
		pthread_mutex_unlock(&mon->lock);
		for (int i = 0; i < 10 && !stop_requested; i++)
			usleep(50000);
	}
	return NULL;
}

#define AUDIO_SOURCE "hd60pro"

/*
 * A run that was killed (SIGKILL, crash, power loss of the session) cannot
 * unload its pipe-source module, and every leftover one is another dead
 * "HD60 Pro Audio" input. Remove them before adding ours.
 */
static void audio_unload_stale(void)
{
	FILE *p = popen("pactl list short modules 2>/dev/null", "r");
	if (!p)
		return;
	char line[1024];
	while (fgets(line, sizeof(line), p)) {
		if (!strstr(line, "module-pipe-source") || !strstr(line, "source_name=" AUDIO_SOURCE " "))
			continue;
		char *end;
		unsigned long id = strtoul(line, &end, 10);
		if (end == line)
			continue;
		char cmd[64];
		snprintf(cmd, sizeof(cmd), "pactl unload-module %lu", id);
		if (system(cmd) == 0)
			fprintf(stderr, "audio: removed a leftover audio source from an earlier run (module %lu)\n", id);
	}
	pclose(p);
}

/* Expose the card's audio as a PipeWire/PulseAudio input named "HD60 Pro Audio". */
static int audio_pipe_open(struct run_ctx *r)
{
	/* A runtime directory only its owner can write: nobody else can pre-create or replace the FIFO. */
	const char *rt = rundir();
	if (!rt) {
		fprintf(stderr, "audio: no runtime directory (XDG_RUNTIME_DIR / RUNTIME_DIRECTORY), audio not exported\n");
		return -1;
	}
	snprintf(r->pipe_path, sizeof(r->pipe_path), "%s/" AUDIO_FIFO, rt);
	if (service_mode) {
		/*
		 * The user's "hd60pro audio-bridge" loads the PipeWire module that reads
		 * the FIFO; the driver only writes to it while someone reads it.
		 */
		if (mkfifo(r->pipe_path, 0600) && errno != EEXIST) {
			fprintf(stderr, "audio: cannot create %s: %s\n", r->pipe_path, strerror(errno));
			r->pipe_path[0] = 0;
			return -1;
		}
		printf("audio: exported through %s (heard in a session running hd60pro-audio.service)\n", r->pipe_path);
		audio_fifo_try_open(r);
		return 0;
	}
	audio_unload_stale();
	unlink(r->pipe_path);

	char cmd[512];
	snprintf(cmd, sizeof(cmd),
		 "pactl load-module module-pipe-source source_name=" AUDIO_SOURCE " file=%s"
		 " format=s16le rate=48000 channels=2 source_properties=device.description=HD60_Pro_Audio",
		 r->pipe_path);
	char id[32] = "";
	FILE *p = popen(cmd, "r");
	bool ok = p && fgets(id, sizeof(id), p);
	if (p && pclose(p) != 0)
		ok = false;
	id[strcspn(id, "\n")] = 0;
	if (!ok || !id[0] || strspn(id, "0123456789") != strlen(id)) {
		fprintf(stderr, "audio: pactl load-module failed, audio not exported\n");
		return -1;
	}
	snprintf(r->pipe_module, sizeof(r->pipe_module), "%s", id);

	/* The module opens its end asynchronously; ENXIO means "no reader yet". */
	for (int i = 0; i < 40 && r->pipe_fd < 0; i++) {
		r->pipe_fd = open(r->pipe_path, O_WRONLY | O_NONBLOCK | O_CLOEXEC | O_NOFOLLOW);
		if (r->pipe_fd < 0 && errno != ENXIO && errno != ENOENT)
			break;
		if (r->pipe_fd < 0)
			usleep(50000);
	}
	struct stat st;
	if (r->pipe_fd < 0 || fstat(r->pipe_fd, &st) || !S_ISFIFO(st.st_mode)) {
		/* Never stream audio into a regular file: it would grow without bound. */
		fprintf(stderr, "audio: cannot open the FIFO %s: %s\n", r->pipe_path,
			r->pipe_fd < 0 ? strerror(errno) : "not a FIFO");
		audio_pipe_close(r);
		return -1;
	}
	printf("audio: PipeWire source \"HD60 Pro Audio\" (module %s)\n", r->pipe_module);
	return 0;
}

/* Service mode: open the FIFO when a reader (the session's PipeWire) has it open. */
static void audio_fifo_try_open(struct run_ctx *r)
{
	double now = mono_s();
	if (!r->pipe_path[0] || now < r->pipe_retry)
		return;
	r->pipe_retry = now + 1;
	int fd = open(r->pipe_path, O_WRONLY | O_NONBLOCK | O_CLOEXEC | O_NOFOLLOW);
	if (fd < 0)
		return;		/* ENXIO: no reader yet */
	struct stat st;
	if (fstat(fd, &st) || !S_ISFIFO(st.st_mode)) {
		close(fd);	/* never stream audio into a regular file: it would grow without bound */
		return;
	}
	r->pipe_fd = fd;
}

static void audio_pipe_close(struct run_ctx *r)
{
	if (r->pipe_fd >= 0)
		close(r->pipe_fd);
	r->pipe_fd = -1;
	if (r->pipe_module[0]) {
		char cmd[64];
		snprintf(cmd, sizeof(cmd), "pactl unload-module %s", r->pipe_module);
		if (system(cmd) != 0)
			fprintf(stderr, "audio: failed to unload module %s\n", r->pipe_module);
		r->pipe_module[0] = 0;
	}
	/* In service mode the session's PipeWire may still hold the FIFO; systemd removes it with /run/hd60pro. */
	if (r->pipe_path[0] && !service_mode)
		unlink(r->pipe_path);
	r->pipe_path[0] = 0;
}

/*
 * audio-bridge [FIFO]: runs in the user's session (hd60pro-audio.service) and
 * never touches the card. It loads the PipeWire/PulseAudio module that reads
 * the service's audio FIFO as the input "HD60 Pro Audio", and loads it again
 * whenever the driver recreates the FIFO (the service restarted), until stopped.
 */
static int audio_bridge(const char *path)
{
	if (path[0] != '/' || strpbrk(path, " \t\n'\"\\$`;&|<>()") || strlen(path) > 200) {
		fprintf(stderr, "audio-bridge: unusable path %s\n", path);
		return 2;
	}
	char module[32] = "";
	ino_t loaded = 0;
	audio_unload_stale();
	while (!stop_requested) {
		struct stat st;
		bool fifo = lstat(path, &st) == 0 && S_ISFIFO(st.st_mode);
		if (module[0] && (!fifo || st.st_ino != loaded)) {
			char cmd[64];
			snprintf(cmd, sizeof(cmd), "pactl unload-module %s", module);
			if (system(cmd) != 0)
				fprintf(stderr, "audio-bridge: failed to unload module %s\n", module);
			module[0] = 0;
			printf("audio-bridge: the driver's audio went away\n");
			fflush(stdout);
		}
		if (fifo && !module[0]) {
			char cmd[512], id[32] = "";
			snprintf(cmd, sizeof(cmd),
				 "pactl load-module module-pipe-source source_name=" AUDIO_SOURCE " file=%s"
				 " format=s16le rate=48000 channels=2 source_properties=device.description=HD60_Pro_Audio",
				 path);
			FILE *p = popen(cmd, "r");
			bool ok = p && fgets(id, sizeof(id), p);
			if (p && pclose(p) != 0)
				ok = false;
			id[strcspn(id, "\n")] = 0;
			if (ok && id[0] && strspn(id, "0123456789") == strlen(id)) {
				snprintf(module, sizeof(module), "%s", id);
				loaded = st.st_ino;
				printf("audio-bridge: PipeWire source \"HD60 Pro Audio\" (module %s)\n", module);
			} else {
				fprintf(stderr, "audio-bridge: pactl load-module failed; trying again\n");
			}
			fflush(stdout);
		}
		for (int i = 0; i < 20 && !stop_requested; i++)
			usleep(100000);
	}
	if (module[0]) {
		char cmd[64];
		snprintf(cmd, sizeof(cmd), "pactl unload-module %s", module);
		if (system(cmd) != 0)
			fprintf(stderr, "audio-bridge: failed to unload module %s\n", module);
	}
	return 0;
}

/*
 * Status for the companion app: one JSON object in rundir()/hd60pro.status,
 * replaced atomically whenever something changes and removed on exit.
 */
static char status_path[256];

static void status_write(const char *state, const struct video_mode *v, const char *hdmi_out, double fps,
			 const char *dev)
{
	const char *rt = rundir();
	if (!rt)
		return;
	char tmp[280];
	snprintf(status_path, sizeof(status_path), "%s/hd60pro.status", rt);
	snprintf(tmp, sizeof(tmp), "%s.tmp", status_path);
	FILE *f = fopen(tmp, "w");
	if (!f)
		return;
	fprintf(f, "{\"state\":\"%s\",\"pid\":%ld,\"hdmi_out\":\"%s\",\"measured_fps\":%.1f", state, (long)getpid(),
		hdmi_out ? hdmi_out : "", fps);
	fprintf(f, ",\"video_device\":\"");
	for (const char *c = dev; *c; c++)	/* a path: escape the two characters JSON cares about */
		fprintf(f, *c == '"' || *c == '\\' ? "\\%c" : "%c", *c);
	fprintf(f, "\"");
	if (v && v->width)
		fprintf(f, ",\"width\":%u,\"height\":%u,\"interlaced\":%s,\"fps\":%u,\"ntsc\":%s,\"audio_rate\":%u",
			v->width, v->interlaced ? v->height * 2 : v->height, v->interlaced ? "true" : "false", v->fps,
			v->ntsc ? "true" : "false", v->audio_rate);
	fprintf(f, "}\n");
	if (fclose(f) == 0)
		rename(tmp, status_path);
	else
		unlink(tmp);
}

static void status_remove(void)
{
	if (status_path[0])
		unlink(status_path);
	status_path[0] = 0;
}

static double mono_s(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec + ts.tv_nsec / 1e9;
}

/*
 * Seconds the system has spent suspended since boot: CLOCK_BOOTTIME keeps
 * counting through suspend and hibernation, CLOCK_MONOTONIC does not.
 */
static double slept_s(void)
{
	struct timespec b, m;
	clock_gettime(CLOCK_BOOTTIME, &b);
	clock_gettime(CLOCK_MONOTONIC, &m);
	return (b.tv_sec - m.tv_sec) + (b.tv_nsec - m.tv_nsec) / 1e9;
}

struct capture_out {
	FILE *video, *h264, *audio;
	unsigned nvideo, nh264, naudio, nkey;
	unsigned long h264_bytes;
	unsigned max_raw;
	FILE *framelog;	/* HD60_FRAMELOG: per-frame time and buffer index */
};

static void on_frame(const struct frame *f, void *arg)
{
	struct capture_out *o = arg;
	switch (f->kind) {
	case FRAME_VIDEO:
		if (o->framelog)
			fprintf(o->framelog, "%.6f %u\n", mono_s(), f->index);
		if (o->nvideo++ < o->max_raw && o->video)
			fwrite(f->data, 1, f->len, o->video);
		break;
	case FRAME_H264:
		o->nh264++;
		o->nkey += f->keyframe;
		o->h264_bytes += f->len;
		if (o->h264)
			fwrite(f->data, 1, f->len, o->h264);
		break;
	case FRAME_AUDIO:
		o->naudio++;
		if (o->audio)
			fwrite(f->data, 1, f->len, o->audio);
		break;
	}
}

static void print_mode(const struct video_mode *v)
{
	static const char *cs[] = { "RGB", "YUV422", "YUV444" };
	printf("%ux%u%c%s%u, audio %u Hz, %s\n", v->width, v->interlaced ? v->height * 2 : v->height,
	       v->interlaced ? 'i' : 'p', v->ntsc ? "~" : "@", v->fps, v->audio_rate, cs[v->cs]);
}

/*
 * Exit status of a "run" worker whose card stopped answering: restarting it
 * cannot help.
 */
#define RUN_EXIT_CARD_GONE 3

/*
 * "run" is split in two processes. This one (the keeper) holds the card open
 * for as long as the driver runs and forks the worker that does everything
 * else. When the worker exits on an error or crashes, the keeper stops the
 * card's DMA, removes the worker's buffer mappings and starts a new worker.
 *
 * The point is that the card is never closed in between: on the last close
 * vfio-pci resets the card, and every reset this card offers is harmful
 * (the D3hot one locks up the machine and is switched off by hd60pro-bind;
 * the bus reset stops the card's firmware until the next restart).
 *
 * Returns -1 in the worker (which carries on with the command), otherwise the
 * keeper's exit status.
 */
static int keeper(struct mz_dev *m)
{
	const pid_t self = getpid();
	unsigned failures = 0;
	double first_failure = 0;
	while (!stop_requested) {
		pid_t pid = fork();
		if (pid < 0) {
			perror("fork");
			return 1;
		}
		if (pid == 0) {
			/* The worker must not outlive the keeper, which owns the card. */
			prctl(PR_SET_PDEATHSIG, SIGTERM);
			if (getppid() != self)
				_exit(1);
			return -1;
		}
		int st = 0;
		bool forwarded = false;
		while (waitpid(pid, &st, 0) < 0) {
			if (errno != EINTR) {
				perror("waitpid");
				break;
			}
			if (stop_requested && !forwarded) {
				kill(pid, SIGTERM);
				forwarded = true;
			}
		}
		/*
		 * The worker's buffers are still mapped (and pinned), and the card
		 * may still be writing frames into them. Its DMA engine does not stop
		 * at once when bus mastering is switched off, and once the buffers
		 * are unmapped every write it still makes is an IOMMU fault: a flood
		 * of those, 60 frames a second, locks the machine up. So the card is
		 * told to STOP first, then bus mastering goes off, and only then are
		 * the buffers unmapped, with pauses in between. Each step is logged
		 * before it is taken.
		 */
		fprintf(stderr, "keeper: worker gone; telling the card to stop\n");
		bool stopped = !m->dead && stream_stop(m) == 0;
		usleep(500000);
		fprintf(stderr, "keeper: switching bus mastering off\n");
		vfio_bus_master(&m->vfio, false);
		usleep(500000);
		if (!stopped) {
			/*
			 * Leave the buffers mapped: a write that still arrives lands in
			 * them, not in an IOMMU fault. Closing the card makes the kernel
			 * reset it before the mappings go away.
			 */
			fprintf(stderr, "keeper: the card did not confirm STOP; closing it (it works again after a restart)\n");
			return 1;
		}
		fprintf(stderr, "keeper: removing the worker's DMA buffers\n");
		vfio_dma_unmap_range(&m->vfio, STREAM_IOVA_START, STREAM_IOVA_END - STREAM_IOVA_START);
		/* A crashed worker cannot remove its status file; the app must not see "streaming". */
		const char *rt = rundir();
		if (rt) {
			char path[256];
			snprintf(path, sizeof(path), "%s/hd60pro.status", rt);
			unlink(path);
		}
		if (stop_requested || (WIFEXITED(st) && WEXITSTATUS(st) == 0))
			return 0;
		if (WIFEXITED(st) && WEXITSTATUS(st) == RUN_EXIT_CARD_GONE) {
			fprintf(stderr, "keeper: the card is not answering; giving up (it works again after a restart)\n");
			return 1;
		}
		if (WIFSIGNALED(st))
			fprintf(stderr, "keeper: the worker was killed by signal %d (%s)\n", WTERMSIG(st), strsignal(WTERMSIG(st)));
		double now = mono_s();
		if (!failures || now - first_failure > 120) {
			failures = 0;
			first_failure = now;
		}
		if (++failures >= 5) {
			fprintf(stderr, "keeper: the worker failed 5 times in 2 minutes; giving up\n");
			return 1;
		}
		fprintf(stderr, "keeper: restarting the worker in 5 seconds\n");
		for (int i = 0; i < 50 && !stop_requested; i++)
			usleep(100000);
	}
	return 0;
}

static void usage(void)
{
	fprintf(stderr,
		"usage: hd60pro [-d BDF] [-v] COMMAND\n"
		"  check                  check that the system is set up safely (touches nothing)\n"
		"  regs                   dump BAR0 mailbox and BAR5 registers (no commands sent)\n"
		"  probe                  handshake with the card and print its firmware version\n"
		"  i2c-read ADDR REG      read one byte (8-bit address, e.g. 0x9c)\n"
		"  i2c-write ADDR REG VAL\n"
		"  i2c-dump ADDR [BANK]   dump 256 registers, optionally selecting a bank first\n"
		"  i2c-scan               probe every 8-bit address for an answering device\n"
		"  detect [SECS]          initialise the HDMI receiver and report the input format\n"
		"  capture PREFIX [SECS]  stream and save PREFIX.yuv (first frames), .h264 and .pcm\n"
		"  passthrough [SECS]     drive HDMI OUT only (no capture)\n"
		"  tx-status [SECS]       read the display EDID and watch HDMI OUT hot-plug state\n"
		"  run [DEV] [PCM]        stream to a v4l2loopback device (default /dev/video60)\n"
		"  service [DEV]          run as the system service (hd60pro.service): state and\n"
		"                         audio in $RUNTIME_DIRECTORY, for hd60pro audio-bridge\n"
		"  audio-bridge [FIFO]    in a user session: make the service's audio a PipeWire input\n"
		"                         (default " SERVICE_RUNDIR "/" AUDIO_FIFO "; never touches the card)\n"
		"  gpio-get PIN\n");
}

static unsigned long num(const char *s)
{
	return strtoul(s, NULL, 0);
}

static void dump_regs(struct mz_dev *m)
{
	printf("BAR0 @ %#llx (%llu KiB), BAR5 @ %#llx\n", (unsigned long long)m->bar0_bus,
	       (unsigned long long)m->vfio.bar[0].size / 1024,
	       (unsigned long long)m->vfio.bar[5].bus_addr);
	for (unsigned off = 0; off < 0x60; off += 16)
		printf("  BAR0+%02x: %08x %08x %08x %08x\n", off, mz_rd(m, off), mz_rd(m, off + 4),
		       mz_rd(m, off + 8), mz_rd(m, off + 12));
	for (unsigned off = 0; off < 0x100; off += 16)
		printf("  BAR5+%02x: %08x %08x %08x %08x\n", off, m->bar5[off / 4], m->bar5[off / 4 + 1],
		       m->bar5[off / 4 + 2], m->bar5[off / 4 + 3]);
}

int main(int argc, char **argv)
{
	const char *bdf = NULL;	/* -d; otherwise the card is found by its PCI ID */
	char found[16];
	int verbose = 0, c;
	while ((c = getopt(argc, argv, "d:vh")) != -1) {
		switch (c) {
		case 'd': bdf = optarg; break;
		case 'v': verbose++; break;
		default: usage(); return 2;
		}
	}
	if (optind >= argc) {
		usage();
		return 2;
	}
	const char *cmd = argv[optind];
	char **arg = argv + optind + 1;
	int nargs = argc - optind - 1;

	static const char *const cmds[] = { "check", "regs", "probe", "i2c-read", "i2c-write", "i2c-dump", "i2c-scan",
					    "rx-reset", "detect", "capture", "passthrough", "tx-status", "run",
					    "gpio-get", "service", "audio-bridge" };
	bool known = false;
	for (unsigned i = 0; i < sizeof(cmds) / sizeof(cmds[0]); i++)
		known |= !strcmp(cmd, cmds[i]);
	if (!known) {	/* before anything is opened: a typo must not touch the card */
		usage();
		return 2;
	}
	if (!strcmp(cmd, "audio-bridge")) {	/* the session side: no card involved */
		install_signals();
		return audio_bridge(nargs ? arg[0] : SERVICE_RUNDIR "/" AUDIO_FIFO);
	}
	if (!strcmp(cmd, "service")) {
		service_mode = true;
		cmd = "run";
		if (nargs > 1)	/* no PCM file in service mode */
			nargs = 1;
	}

	if (!bdf) {
		int n = mz_find_card(found, sizeof(found));
		if (n < 1) {
			fprintf(stderr, "no HD60 Pro found (looked for PCI 12ab:0380/0381, subsystem vendor 1cfa)\n");
			return 1;
		}
		if (n > 1)
			fprintf(stderr, "%d HD60 Pro cards found, using %s (choose another with -d)\n", n, found);
		bdf = found;
	}
	if (geteuid() == 0)
		fprintf(stderr, "warning: running as root is not needed and the audio source will not appear in "
				"your session; give your user access to the VFIO group node instead\n");

	if (!strcmp(cmd, "check")) {
		int r = mz_preflight(bdf, stdout);
		if (!r)
			printf("ok: the card can be used\n");
		return r ? 1 : 0;
	}

	struct mz_dev m;
	if (mz_open(&m, bdf))
		return 1;
	m.verbose = verbose;
	int rc = 0;
	install_signals();

	if (!strcmp(cmd, "run")) {
		int k = keeper(&m);
		if (k >= 0) {
			mz_close(&m);
			return k;
		}
		/* This is the worker: carry on with the command. */
	}

	if (!strcmp(cmd, "regs")) {
		dump_regs(&m);
		goto out;
	}

	if (mz_boot(&m)) {
		/* A worker whose card never answers cannot be helped by a restart. */
		rc = !strcmp(cmd, "run") ? RUN_EXIT_CARD_GONE : 1;
		goto out;
	}
	printf("card firmware version %u.%02u\n", m.board_major, m.board_minor);

	if (!strcmp(cmd, "probe")) {
		int a = mz_bank_read(&m, I2C_MST3367, 0, 0x01);
		int b = mz_bank_read(&m, I2C_MST3367, 0, 0x02);
		printf("MST3367 bank0 reg01=%02x reg02=%02x\n", a & 0xff, b & 0xff);
		printf("IT6612 reg00..03:");
		for (int r = 0; r < 4; r++)
			printf(" %02x", mz_i2c_read(&m, I2C_IT6612, r) & 0xff);
		printf("\n");
	} else if (!strcmp(cmd, "i2c-read") && nargs == 2) {
		int v = mz_i2c_read(&m, num(arg[0]), num(arg[1]));
		if (v < 0)
			rc = 1;
		else
			printf("%02x\n", v);
	} else if (!strcmp(cmd, "i2c-write") && nargs == 3) {
		rc = mz_i2c_write(&m, num(arg[0]), num(arg[1]), num(arg[2])) ? 1 : 0;
	} else if (!strcmp(cmd, "i2c-dump") && (nargs == 1 || nargs == 2)) {
		uint8_t addr = num(arg[0]);
		if (nargs == 2)
			mz_i2c_write(&m, addr, 0, num(arg[1]));
		for (int row = 0; row < 256; row += 16) {
			uint8_t buf[16];
			printf("%02x:", row);
			if (mz_i2c_read_n(&m, addr, row, buf, 16)) {
				printf(" (timeout)\n");
				continue;
			}
			for (int i = 0; i < 16; i++)
				printf(" %02x", buf[i]);
			printf("\n");
		}
	} else if (!strcmp(cmd, "i2c-scan")) {
		/* The card firmware does not report NAKs; look for non-0xff answers. */
		for (int a = 2; a < 256; a += 2) {
			int v0 = mz_i2c_read(&m, a, 0), v1 = mz_i2c_read(&m, a, 1);
			if ((v0 >= 0 && v0 != 0xff) || (v1 >= 0 && v1 != 0xff))
				printf("  %02x: reg0=%02x reg1=%02x\n", a, v0 & 0xff, v1 & 0xff);
		}
	} else if (!strcmp(cmd, "rx-reset")) {
		/* GPIO setup from HwBackgroundInitialize, reset from MST3367_HwInitialize. */
		static const uint8_t dir[][2] = { {0, 1}, {1, 0}, {2, 0}, {6, 1}, {8, 0}, {9, 0}, {10, 0}, {11, 0} };
		for (unsigned i = 0; i < sizeof(dir) / sizeof(dir[0]); i++)
			mz_gpio_dir(&m, dir[i][0], dir[i][1]);
		mz_gpio_set(&m, 9, 1);
		usleep(50000);
		mz_gpio_set(&m, 9, 0);
		usleep(50000);
		mz_gpio_set(&m, 9, 1);
		usleep(50000);
		mz_gpio_set(&m, 8, 0);
		usleep(50000);
		for (int bank = 0; bank < 3; bank++) {
			printf("MST3367 bank %d:", bank);
			for (int r = 0; r < 16; r++)
				printf(" %02x", mz_bank_read(&m, I2C_MST3367, bank, r) & 0xff);
			printf("\n");
		}
		printf("IT6612 reg00..07:");
		for (int r = 0; r < 8; r++)
			printf(" %02x", mz_i2c_read(&m, I2C_IT6612, r) & 0xff);
		printf("\n");
	} else if (!strcmp(cmd, "detect")) {
		unsigned secs = nargs ? num(arg[0]) : 10;
		mst3367_init(&m);
		struct video_mode cur = { 0 };
		int had = -1;
		for (unsigned i = 0; i < secs * 2 && !stop_requested; i++) {
			struct video_mode v;
			int r = mst3367_detect(&m, &v);
			if (r != had || (r == 1 && !mode_equal(&v, &cur))) {
				if (r == 1) {
					printf("signal: ");
					print_mode(&v);
					mst3367_setup_csc(&m, v.cs);
				} else {
					printf("no signal\n");
				}
				fflush(stdout);
				had = r;
				cur = v;
			}
			usleep(500000);
		}
	} else if (!strcmp(cmd, "capture") && nargs >= 1) {
		/* capture PREFIX [SECS]: writes PREFIX.yuv (I420), PREFIX.h264, PREFIX.pcm */
		unsigned secs = nargs > 1 ? num(arg[1]) : 5;
		struct stream s;
		struct capture_out o = { .max_raw = 3 };
		bool started = false;
		if (stream_alloc(&m, &s, false) || stream_register_buffers(&m, &s)) {
			fprintf(stderr, "buffer setup failed\n");
			rc = 1;
			goto capture_done;
		}
		mst3367_init(&m);
		struct video_mode v;
		int got = 0;
		for (int i = 0; i < 20 && got != 1 && !stop_requested; i++) {
			got = mst3367_detect(&m, &v);
			if (got != 1)
				usleep(250000);
		}
		if (got != 1) {
			fprintf(stderr, "no input signal\n");
			rc = 1;
			goto capture_done;
		}
		printf("input: ");
		print_mode(&v);
		mst3367_setup_csc(&m, v.cs);
		char path[512];
		if (getenv("HD60_FRAMELOG"))
			o.framelog = fopen(getenv("HD60_FRAMELOG"), "w");
		if (getenv("HD60_IRQLOG"))
			s.irqlog = fopen(getenv("HD60_IRQLOG"), "w");
		snprintf(path, sizeof(path), "%s.yuv", arg[0]);
		o.video = fopen(path, "wb");
		snprintf(path, sizeof(path), "%s.h264", arg[0]);
		o.h264 = fopen(path, "wb");
		snprintf(path, sizeof(path), "%s.pcm", arg[0]);
		o.audio = fopen(path, "wb");
		if (!o.video || !o.h264 || !o.audio) {
			fprintf(stderr, "cannot create %s.{yuv,h264,pcm}: %s\n", arg[0], strerror(errno));
			rc = 1;
			goto capture_done;
		}
		if (stream_start(&m, &s, &v, v.colorimetry)) {
			rc = 1;
			goto capture_done;
		}
		started = true;
		/* Size of one frame as delivered; stream_start() checked it fits the buffer. */
		size_t frame_bytes = (size_t)((v.width + 15) & ~15u) * v.height * (v.interlaced ? 2 : 1) * 3 / 2;
		for (unsigned t = 0; t < secs * 2000 && !stop_requested; t++) {
			stream_poll(&m, &s, on_frame, &o);
			usleep(500);
			if (t % 500 == 0) {
				const uint32_t *vb = s.video[0].virt;
				uint32_t sum = 0;
				for (size_t i = 0; i < frame_bytes / 6; i += 97)
					sum = sum * 31 + vb[i];
				printf("    t=%.2fs video sum %08x head %08x %08x idx40 %08x\n", t / 2000.0, sum, vb[0], vb[1],
				       mz_rd(&m, 0x40));
				if (getenv("HD60_CLEAR"))
					memset(s.video[0].virt, 0, frame_bytes);
			}
			if (t % 2000 == 1999) {
				printf("  %us: raw %u, h264 %u (%u key, %lu KiB), audio %u, idx %08x %08x %08x %08x\n",
				       t / 2000 + 1, o.nvideo, o.nh264, o.nkey, o.h264_bytes / 1024, o.naudio,
				       mz_rd(&m, 0x40), mz_rd(&m, 0x44), mz_rd(&m, 0x48), mz_rd(&m, 0x4c));
				fflush(stdout);
			}
		}
		stream_stop(&m);
		started = false;
		printf("irq: %u interrupts, bits seen %08x\n", s.irq_count, s.irq_seen);
		const struct dma_buf *chk[] = { &s.video[0], &s.enc[0][0], &s.audio };
		const char *nm[] = { "video", "enc", "audio" };
		for (int b = 0; b < 3; b++) {
			const uint8_t *p = chk[b]->virt;
			size_t nz = 0;
			for (size_t i = 0; i < chk[b]->size; i++)
				nz += p[i] != 0;
			printf("%s buffer: %zu/%zu nonzero bytes, head:", nm[b], nz, chk[b]->size);
			for (int i = 0; i < 32; i++)
				printf(" %02x", p[i]);
			printf("\n");
		}
		snprintf(path, sizeof(path), "%s.last.yuv", arg[0]);
		FILE *lf = fopen(path, "wb");
		if (lf) {
			fwrite(s.video[0].virt, 1, frame_bytes, lf);
			fclose(lf);
		} else {
			perror(path);
		}
capture_done:;
		/* Stop the card before its buffers are unmapped, whatever went wrong. */
		bool quiet = !started || m.dead || stream_stop(&m) == 0;
		if (o.video)
			fclose(o.video);
		if (o.h264)
			fclose(o.h264);
		if (o.audio)
			fclose(o.audio);
		if (o.framelog)
			fclose(o.framelog);
		if (s.irqlog)
			fclose(s.irqlog);
		if (quiet) {
			stream_free(&m, &s);
		} else {
			/* Exiting closes the card: the kernel resets it before the mappings go away. */
			fprintf(stderr, "the card did not confirm STOP; leaving its buffers to the kernel\n");
			rc = 1;
		}
	} else if (!strcmp(cmd, "tx-status")) {
		/* tx-status [SECS]: watch the IT6612 status registers and try a DDC EDID read */
		unsigned secs = nargs ? num(arg[0]) : 20;
		struct it6612 tx = { .verbose = 1 };
		if (it6612_init(&tx, &m)) {
			rc = 1;
			goto out;
		}
		uint8_t edid[128];
		int er = it6612_read_edid(&tx, edid, 0);
		printf("EDID block 0 via DDC: %s", er ? "failed" : "read:");
		if (!er)
			for (int i = 0; i < 16; i++)
				printf(" %02x", edid[i]);
		printf("\n");
		int last = -1;
		for (unsigned i = 0; i < secs * 5 && !stop_requested; i++) {
			int st = mz_i2c_read(&m, I2C_IT6612, 0x0e), i6 = mz_i2c_read(&m, I2C_IT6612, 6);
			int v = st << 8 | i6;
			if (v != last) {
				printf("%5.1fs  sys_status=%02x (HPD %d, RxSense %d)  int6=%02x\n", i / 5.0, st, !!(st & 0x40),
				       !!(st & 0x10), i6);
				fflush(stdout);
				last = v;
			}
			usleep(200000);
		}
	} else if (!strcmp(cmd, "passthrough")) {
		/* passthrough [SECS]: drive HDMI OUT only, no capture */
		unsigned secs = nargs ? num(arg[0]) : 30;
		mst3367_init(&m);
		struct it6612 tx = { .verbose = verbose };
		if (it6612_init(&tx, &m)) {
			rc = 1;
			goto out;
		}
		const char *state = NULL;
		for (unsigned i = 0; i < secs * 4 && !stop_requested; i++) {
			struct video_mode v;
			int got = mst3367_detect(&m, &v);
			if (got == 1) {
				mst3367_setup_csc(&m, v.cs);
				tx.tv_mode = it6612_tv_mode(v.width, v.height, v.fps);
			}
			double t0 = mono_s();
			it6612_timer(&tx, got == 1 ? &v : NULL, got == 1);
			if (verbose)
				printf("tick: timer %.1f ms, input hdcp %d, tx hdcp ok %d\n", (mono_s() - t0) * 1000, v.hdcp,
				       *(int32_t *)&tx.st[0x24]);
			if (state != it6612_state_name(&tx)) {
				state = it6612_state_name(&tx);
				printf("HDMI out: %s (input %s, tx mode %#x, VIC %u)\n", state, got == 1 ? "locked" : "none",
				       tx.tv_mode, tx.st[0]);
				fflush(stdout);
			}
			usleep(250000);
		}
	} else if (!strcmp(cmd, "run")) {
		/* run [V4L2DEV] [PCMFILE]: stream to a v4l2loopback device until interrupted */
		const char *dev = nargs > 0 ? arg[0] : "/dev/video60";
		struct run_ctx r = { .out.fd = -1 };
		r.pipe_fd = -1;
		struct stream s;
		bool streaming = false;
		if (stream_alloc(&m, &s, false) || stream_register_buffers(&m, &s)) {
			fprintf(stderr, "buffer setup failed\n");
			rc = 1;
			goto run_done;
		}
		if (nargs > 1 && !(r.pcm = fopen(arg[1], "wb")))
			perror(arg[1]);
		audio_pipe_open(&r);
		mst3367_init(&m);
		struct monitor mon = { .m = &m, .tx.verbose = verbose };
		pthread_mutex_init(&mon.lock, NULL);
		mon.tx_ok = it6612_init(&mon.tx, &m) == 0;
		if (!mon.tx_ok)
			fprintf(stderr, "HDMI OUT is not available; capturing only\n");
		pthread_t mon_thread;
		if (pthread_create(&mon_thread, NULL, monitor_main, &mon)) {
			fprintf(stderr, "cannot start the signal monitor thread\n");
			rc = 1;
			goto run_done;
		}
		struct video_mode cur = { 0 };
		bool rejected = false;	/* cur was reported as not capturable */
		bool out_busy = false;	/* cur is capturable, but the loopback is held at another size */
		double out_retry = 0;
		const char *shown_hdmi = NULL;
		double shown_fps = 0;
		bool status_dirty = true;
		unsigned seen_seq = 0;
		double last_report = mono_s();
		const double slept_at_start = slept_s();
		while (!stop_requested) {
			double now = mono_s();
			/*
			 * Suspend cuts the card's power: on resume its firmware boots again
			 * and has forgotten the handshake, the DMA buffers and the receiver
			 * setup, so it would report "no signal" forever. Exit with an error
			 * so systemd restarts the driver and it sets the card up again.
			 */
			if (slept_s() - slept_at_start > 1) {
				fprintf(stderr, "the system was suspended, which resets the card: restarting the driver\n");
				rc = 1;
				break;
			}
			/* Either thread may find the card gone; stop touching it and let systemd retry. */
			if (m.dead) {
				fprintf(stderr, "the card stopped answering (removed, or reset by something else)\n");
				streaming = false;	/* nothing left to send STOP to */
				rc = 1;
				break;
			}
			pthread_mutex_lock(&mon.lock);
			unsigned seq = mon.seq;
			int got = mon.got;
			struct video_mode v = mon.mode;
			const char *hdmi = mon.tx_name;
			pthread_mutex_unlock(&mon.lock);
			if (hdmi != shown_hdmi) {
				shown_hdmi = hdmi;
				status_dirty = true;
			}
			if (seq != seen_seq) {
				seen_seq = seq;
				if (got != 1 && (streaming || rejected || out_busy)) {
					printf("signal lost\n");
					fflush(stdout);
					if (streaming) {
						stream_stop(&m);
						v4l2out_close(&r.out);
					}
					streaming = rejected = out_busy = false;
					status_dirty = true;
				} else if (got == 1 && ((!streaming && !rejected && !out_busy) || !mode_equal(&v, &cur))) {
					if (streaming) {
						stream_stop(&m);
						v4l2out_close(&r.out);
						streaming = false;
					}
					printf("signal: ");
					print_mode(&v);
					fflush(stdout);
					cur = v;
					status_dirty = true;
					shown_fps = 0;
					out_busy = false;
					rejected = !stream_mode_fits(&v);
					if (rejected) {
						/* HDMI OUT keeps working; wait for a mode that can be captured. */
						fprintf(stderr, "this mode is too large to capture; waiting for another\n");
						continue;
					}
					out_retry = 0;	/* open the output right away, below */
					out_busy = true;
				}
			}
			/*
			 * Start capturing cur. While another program (a preview, a recording,
			 * OBS) still has the loopback open at the previous size, v4l2loopback
			 * keeps that size; keep HDMI OUT running and try again every second.
			 */
			if (out_busy && now >= out_retry) {
				unsigned h = cur.interlaced ? cur.height * 2 : cur.height;
				r.stride = (cur.width + 15) & ~15u;
				int e = v4l2out_open(&r.out, dev, cur.width, h, cur.fps);
				if (e == -EBUSY) {
					if (!out_retry)
						fprintf(stderr, "%s is still open at the previous size in another program; "
							"capture starts when it closes it\n", dev);
					out_retry = now + 1;
				} else if (e) {
					rc = 1;
					break;
				} else if (stream_start(&m, &s, &cur, cur.colorimetry)) {
					stream_stop(&m);	/* a half-configured card must not be left running */
					v4l2out_close(&r.out);
					rc = 1;
					break;
				} else {
					streaming = true;
					out_busy = false;
					status_dirty = true;
				}
			}
			if (streaming && stream_poll(&m, &s, on_run_frame, &r) == -ENODEV) {
				fprintf(stderr, "the card stopped answering (removed, or reset by something else)\n");
				streaming = false;	/* nothing left to send STOP to */
				rc = 1;
				break;
			}
			if (status_dirty) {
				status_dirty = false;
				bool has_mode = streaming || rejected || out_busy;
				status_write(streaming ? "streaming" : rejected ? "unsupported" : out_busy ? "device_busy" : "no_signal",
					     has_mode ? &cur : NULL, shown_hdmi, streaming ? shown_fps : 0, dev);
			}
			usleep(streaming ? 500 : 50000);
			if (now - last_report >= 5) {
				printf("  %.1f fps video, %.1f audio periods/s\n", r.frames / (now - last_report),
				       r.audio / (now - last_report));
				fflush(stdout);
				shown_fps = r.frames / (now - last_report);
				status_dirty = true;
				r.frames = r.audio = 0;
				last_report = now;
			}
		}
		status_remove();
		/* The monitor only exits on a stop request; without this an error exit would hang in join. */
		stop_requested = 1;
		pthread_join(mon_thread, NULL);
run_done:;
		/* The card may only lose its buffers once it has confirmed STOP (see keeper()). */
		bool quiet = !streaming || m.dead || stream_stop(&m) == 0;
		v4l2out_close(&r.out);
		if (r.pcm)
			fclose(r.pcm);
		audio_pipe_close(&r);
		if (quiet) {
			stream_free(&m, &s);
		} else {
			fprintf(stderr, "the card did not confirm STOP; leaving its buffers mapped for the keeper\n");
			if (!rc)
				rc = 1;
		}
		if (m.dead)
			rc = RUN_EXIT_CARD_GONE;
	} else if (!strcmp(cmd, "gpio-get") && nargs == 1) {
		int v = mz_gpio_get(&m, num(arg[0]));
		if (v < 0) {
			fprintf(stderr, "gpio-get failed (pins are 0..31)\n");
			rc = 1;
		} else {
			printf("%d\n", v);
		}
	} else {
		usage();
		rc = 2;
	}
out:
	mz_close(&m);
	return rc;
}
