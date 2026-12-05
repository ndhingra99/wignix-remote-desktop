/*
 * wrd-view: the WigNix remote desktop viewer.
 *
 *   wrd-view HOST [WIDTHxHEIGHT]
 *
 * Reads an MPEG-1 stream from HOST port 5600 and shows it in an Xv window;
 * keyboard and mouse in the window go to HOST port 5601 for wrd-inject.
 * WIDTHxHEIGHT is the remote screen, for mouse coordinates (default 1022x750).
 * WRD_DEBUG=1 prints every input line sent.
 *
 * The decoder writes straight into shared memory Xv images (YV12: its U and V
 * planes just trade places), so no frame is copied or converted, and the
 * overlay scales it to the window. An image is reused only once the decoder
 * has let go of it and the server has finished showing it. Only the newest
 * decoded frame is shown, so the picture never falls behind the stream.
 *
 * Input follows TigerVNC's viewer: a key's release repeats the keysym its
 * press sent, everything held is released when the window loses focus, the
 * pointer position goes out with every move and before every button, and the
 * remote cursor is not drawn into the video: the local one is the cursor.
 */
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/cursorfont.h>
#include <X11/extensions/XShm.h>
#include <X11/extensions/Xvlib.h>
#include <libavcodec/avcodec.h>
#include <errno.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ipc.h>
#include <sys/shm.h>
#include <sys/socket.h>
#include <unistd.h>

#define YV12 0x32315659
#define NIMG 6

struct img {
	XvImage *im;
	XShmSegmentInfo shm;
	int decoder;	/* the decoder holds it */
	int server;	/* puts the server has not completed */
};

static Display *d;
static XvPortID port;
static struct img pool[NIMG];
static int pw, ph;		/* allocated (aligned) size of the pool images */
static int is, debug;

static void die(const char *m) { fprintf(stderr, "wrd-view: %s\n", m); exit(1); }

static void sendf(const char *fmt, ...)
{
	char line[64];
	va_list ap;
	int n;

	va_start(ap, fmt);
	n = vsnprintf(line, sizeof line, fmt, ap);
	va_end(ap);
	if (debug)
		fputs(line, stderr);
	if (write(is, line, n) != n)
		die("input write failed");
}

static int dial(const char *host, const char *port_)
{
	struct addrinfo h = { .ai_socktype = SOCK_STREAM }, *r;
	int s, one = 1;

	if (getaddrinfo(host, port_, &h, &r))
		die("cannot resolve host");
	s = socket(r->ai_family, SOCK_STREAM, 0);
	if (s < 0 || connect(s, r->ai_addr, r->ai_addrlen))
		die("cannot connect");
	setsockopt(s, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
	freeaddrinfo(r);
	return s;
}

static XvPortID yv12_port(void)
{
	XvAdaptorInfo *ai;
	unsigned na, i, j;
	int nf, k;

	if (XvQueryAdaptors(d, DefaultRootWindow(d), &na, &ai) != Success)
		return 0;
	for (i = 0; i < na; i++) {
		if (!(ai[i].type & XvImageMask))
			continue;
		for (j = 0; j < ai[i].num_ports; j++) {
			XvPortID p = ai[i].base_id + j;
			XvImageFormatValues *f = XvListImageFormats(d, p, &nf);

			for (k = 0; k < nf; k++)
				if (f[k].id == YV12 && XvGrabPort(d, p, CurrentTime) == Success) {
					XFree(f);
					return p;
				}
			XFree(f);
		}
	}
	return 0;
}

static void pool_free(void)
{
	for (int i = 0; i < NIMG; i++)
		if (pool[i].im) {
			XShmDetach(d, &pool[i].shm);
			XFree(pool[i].im);
			shmdt(pool[i].shm.shmaddr);
			pool[i].im = NULL;
		}
}

static void pool_alloc(int w, int h)
{
	pool_free();
	for (int i = 0; i < NIMG; i++) {
		struct img *p = &pool[i];

		p->im = XvShmCreateImage(d, port, YV12, NULL, w, h, &p->shm);
		p->shm.shmid = shmget(IPC_PRIVATE, p->im->data_size, IPC_CREAT | 0600);
		p->shm.shmaddr = p->im->data = shmat(p->shm.shmid, NULL, 0);
		p->shm.readOnly = False;
		XShmAttach(d, &p->shm);
		p->decoder = p->server = 0;
	}
	XSync(d, False);
	for (int i = 0; i < NIMG; i++)
		shmctl(pool[i].shm.shmid, IPC_RMID, NULL);
	pw = w; ph = h;
}

static void img_release(void *opaque, uint8_t *data)
{
	(void)data;
	((struct img *)opaque)->decoder = 0;
}

/* Hand the decoder a free pool image; fall back to its own buffers if none is. */
static int get_buffer(AVCodecContext *cx, AVFrame *f, int flags)
{
	int w = f->width, h = f->height, align[AV_NUM_DATA_POINTERS];
	struct img *p = NULL;

	avcodec_align_dimensions2(cx, &w, &h, align);
	if (w != pw || h != ph) {
		for (int i = 0; i < NIMG; i++)
			if (pool[i].im && (pool[i].decoder || pool[i].server))
				return avcodec_default_get_buffer2(cx, f, flags);
		pool_alloc(w, h);
	}
	for (int i = 0; i < NIMG && !p; i++)
		if (!pool[i].decoder && !pool[i].server)
			p = &pool[i];
	if (!p)
		return avcodec_default_get_buffer2(cx, f, flags);
	for (int i = 0; i < 3; i++)
		if (p->im->pitches[i] % align[i])
			return avcodec_default_get_buffer2(cx, f, flags);

	f->data[0] = (uint8_t *)p->im->data + p->im->offsets[0];
	f->data[1] = (uint8_t *)p->im->data + p->im->offsets[2];	/* U */
	f->data[2] = (uint8_t *)p->im->data + p->im->offsets[1];	/* V */
	f->linesize[0] = p->im->pitches[0];
	f->linesize[1] = p->im->pitches[2];
	f->linesize[2] = p->im->pitches[1];
	f->buf[0] = av_buffer_create((uint8_t *)p->im->data, p->im->data_size, img_release, p, 0);
	if (!f->buf[0])
		return AVERROR(ENOMEM);
	p->decoder = 1;
	return 0;
}

static struct img *img_of(AVFrame *f)
{
	for (int i = 0; i < NIMG; i++)
		if (pool[i].im && f->data[0] == (uint8_t *)pool[i].im->data + pool[i].im->offsets[0])
			return &pool[i];
	return NULL;
}

int main(int argc, char **argv)
{
	int rw = 1022, rh = 750, ww, wh, show = 0, moved = 0, mx = 0, my = 0, buttons = 0;
	static uint8_t buf[65536 + AV_INPUT_BUFFER_PADDING_SIZE];
	static KeySym down[256];	/* keysym sent for each held keycode */
	struct img *shown = NULL, spare = { 0 };
	ssize_t n = 0;

	if (argc < 2)
		die("usage: wrd-view HOST [WIDTHxHEIGHT]");
	if (argc > 2 && sscanf(argv[2], "%dx%d", &rw, &rh) != 2)
		die("size is WIDTHxHEIGHT");
	debug = getenv("WRD_DEBUG") != NULL;
	ww = rw; wh = rh;

	int vs = dial(argv[1], "5600");
	is = dial(argv[1], "5601");
	if (!(d = XOpenDisplay(NULL)))
		die("cannot open the display");
	if (!(port = yv12_port()))
		die("no Xv port takes YV12");
	int completion = XShmGetEventBase(d) + ShmCompletion;

	Window w = XCreateSimpleWindow(d, DefaultRootWindow(d), 0, 0, ww, wh, 0, 0, 0);
	XWMHints hints = { .flags = InputHint, .input = True };
	XSetWMHints(d, w, &hints);
	XStoreName(d, w, "remote desktop");
	XDefineCursor(d, w, XCreateFontCursor(d, XC_left_ptr));
	XSelectInput(d, w, KeyPressMask | KeyReleaseMask | ButtonPressMask | ButtonReleaseMask |
		PointerMotionMask | LeaveWindowMask | FocusChangeMask | StructureNotifyMask | ExposureMask);
	XMapWindow(d, w);
	GC gc = XCreateGC(d, w, 0, NULL);

	const AVCodec *c = avcodec_find_decoder(AV_CODEC_ID_MPEG1VIDEO);
	AVCodecParserContext *pc = av_parser_init(AV_CODEC_ID_MPEG1VIDEO);
	AVCodecContext *cx = avcodec_alloc_context3(c);
	AVPacket *pkt = av_packet_alloc();
	AVFrame *fr = av_frame_alloc(), *latest = av_frame_alloc();
	cx->flags |= AV_CODEC_FLAG_LOW_DELAY;
	cx->thread_count = 1;
	cx->get_buffer2 = get_buffer;
	if (!pc || avcodec_open2(cx, c, NULL) < 0)
		die("cannot open the MPEG-1 decoder");

	for (;;) {
		struct pollfd p[2] = { { vs, POLLIN, 0 }, { ConnectionNumber(d), POLLIN, 0 } };

		if (!XPending(d))
			poll(p, 2, -1);

		/* Decode everything that has arrived; keep the newest frame. */
		while ((n = recv(vs, buf, 65536, MSG_DONTWAIT)) > 0) {
			uint8_t *q = buf;

			while (n > 0) {
				int used = av_parser_parse2(pc, cx, &pkt->data, &pkt->size, q, n,
					AV_NOPTS_VALUE, AV_NOPTS_VALUE, 0);
				q += used; n -= used;
				if (!pkt->size || avcodec_send_packet(cx, pkt) < 0)
					continue;
				while (avcodec_receive_frame(cx, fr) == 0) {
					av_frame_unref(latest);
					av_frame_move_ref(latest, fr);
					show = 1;
				}
			}
		}
		if (n == 0)
			die("the server closed the stream");
		if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK)
			die("stream read failed");

		while (XPending(d)) {
			XEvent e;

			XNextEvent(d, &e);
			if (e.type == completion) {
				for (int i = 0; i < NIMG; i++)
					if (pool[i].im && pool[i].shm.shmseg == ((XShmCompletionEvent *)&e)->shmseg &&
					    pool[i].server)
						pool[i].server--;
				continue;
			}
			switch (e.type) {
			case KeyPress: {
				KeyCode kc = e.xkey.keycode;
				KeySym ks = XLookupKeysym(&e.xkey, 0);

				if (ks == NoSymbol)
					break;
				down[kc] = ks;
				sendf("k %lu 1\n", ks);
				break;
			}
			case KeyRelease:
				if (down[e.xkey.keycode]) {
					sendf("k %lu 0\n", down[e.xkey.keycode]);
					down[e.xkey.keycode] = 0;
				}
				break;
			case FocusOut:	/* nothing stays held once the window lets go */
				for (int k = 0; k < 256; k++)
					if (down[k]) {
						sendf("k %lu 0\n", down[k]);
						down[k] = 0;
					}
				/* fall through */
			case LeaveNotify:
				for (int b = 1; b <= 5; b++)
					if (buttons & (1 << b)) {
						sendf("b %d 0\n", b);
						buttons &= ~(1 << b);
					}
				break;
			case MotionNotify:
				mx = e.xmotion.x; my = e.xmotion.y; moved = 1;
				break;
			case ButtonPress:
			case ButtonRelease:
				mx = e.xbutton.x; my = e.xbutton.y;
				sendf("m %d %d\n", mx * rw / ww, my * rh / wh);
				moved = 0;
				sendf("b %u %d\n", e.xbutton.button, e.type == ButtonPress);
				if (e.xbutton.button <= 5) {
					if (e.type == ButtonPress)
						buttons |= 1 << e.xbutton.button;
					else
						buttons &= ~(1 << e.xbutton.button);
				}
				break;
			case ConfigureNotify:
				ww = e.xconfigure.width; wh = e.xconfigure.height;
				break;
			case Expose:
				show = latest->data[0] != NULL;
				break;
			}
		}
		if (moved) {
			int x = mx < 0 ? 0 : mx >= ww ? ww - 1 : mx, y = my < 0 ? 0 : my >= wh ? wh - 1 : my;
			sendf("m %d %d\n", x * rw / ww, y * rh / wh);
			moved = 0;
		}

		if (show && latest->data[0]) {
			struct img *s = img_of(latest);

			if (!s) {	/* the decoder used its own buffer: copy it once */
				if (!spare.im || spare.im->width < latest->width || spare.im->height < latest->height) {
					spare.im = XvShmCreateImage(d, port, YV12, NULL, latest->width, latest->height, &spare.shm);
					spare.shm.shmid = shmget(IPC_PRIVATE, spare.im->data_size, IPC_CREAT | 0600);
					spare.shm.shmaddr = spare.im->data = shmat(spare.shm.shmid, NULL, 0);
					XShmAttach(d, &spare.shm); XSync(d, False);
					shmctl(spare.shm.shmid, IPC_RMID, NULL);
				}
				for (int pl = 0; pl < 3; pl++) {
					int src = pl == 0 ? 0 : pl == 1 ? 2 : 1;
					int h = pl ? (latest->height + 1) / 2 : latest->height;
					int wd = pl ? (latest->width + 1) / 2 : latest->width;
					for (int y = 0; y < h; y++)
						memcpy(spare.im->data + spare.im->offsets[pl] + y * spare.im->pitches[pl],
							latest->data[src] + y * latest->linesize[src], wd);
				}
				s = &spare;
			}
			XvShmPutImage(d, port, w, gc, s->im, 0, 0, latest->width, latest->height,
				0, 0, ww, wh, s != &spare);
			if (s != &spare)
				s->server++;
			shown = s;
			show = 0;
		}
		(void)shown;
		XFlush(d);
	}
}
