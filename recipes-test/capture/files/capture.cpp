// capture: capture processed frames from the ISP through libcamera and
// raw Bayer frames from the CPI video node at the same time.
//
// libcamera owns the ISP pipeline (sensor, CSI-2, CPI ISP port, ISP, MI). The
// CPI node is a plain V4L2 capture node on the same media graph; the RkISP1
// pipeline handler does not know it, so it is driven directly. The ISP output
// can be scaled down by the ISP resizer. The CPI raw frames are always the
// size the sensor sends, so the raw size follows the sensor mode.
//
// Build (Yocto recipe capture):
//   ${CXX} -std=c++17 capture.cpp $(pkg-config --cflags --libs libcamera)

#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <getopt.h>
#include <linux/videodev2.h>
#include <map>
#include <memory>
#include <mutex>
#include <poll.h>
#include <string>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <thread>
#include <unistd.h>
#include <vector>

#include <libcamera/libcamera.h>

using namespace libcamera;

struct Options {
	unsigned int camIndex = 0;
	unsigned int frames = 10;
	bool useIsp = true;
	bool useRaw = true;
	bool rawFirst = false;

	/* ISP (libcamera) stream: any size the ISP resizer can produce. */
	unsigned int ispWidth = 1296;
	unsigned int ispHeight = 972;
	std::string ispFormat = "NV12";
	std::string ispFile = "isp_out.yuv";

	/* CPI raw stream: must equal the sensor output. 0 = follow the sensor. */
	unsigned int rawWidth = 0;
	unsigned int rawHeight = 0;
	std::string rawFormat = "BA10";
	std::string rawDev = "/dev/video0";
	std::string rawFile = "cpi_out.raw";
};

/* True for a Bayer name such as SGRBG10 or SRGGB12_CSI2P. */
static bool isBayerName(const std::string &name)
{
	if (name.empty() || name[0] != 'S')
		return false;
	for (const char *p : { "RGGB", "GRBG", "GBRG", "BGGR" })
		if (name.compare(1, 4, p) == 0)
			return true;
	return false;
}

/* fwrite() that reports a full disk instead of silently truncating. */
static bool writeAll(const void *data, size_t len, FILE *out, const char *who)
{
	static std::atomic<bool> reported{ false };

	if (fwrite(data, 1, len, out) == len)
		return true;

	if (!reported.exchange(true))
		fprintf(stderr,
			"%s: write failed (%s); the output file is incomplete. "
			"/var/volatile is RAM, use a disk or NFS path\n",
			who, strerror(errno));
	return false;
}

static bool parseSize(const char *s, unsigned int *w, unsigned int *h)
{
	return sscanf(s, "%ux%u", w, h) == 2 && *w && *h;
}

static unsigned int fourccFromString(const std::string &s)
{
	if (s.size() != 4)
		return 0;
	return v4l2_fourcc(s[0], s[1], s[2], s[3]);
}

/* Bits per sample of a raw Bayer fourcc, for the libcamera sensor config. */
static unsigned int rawBitDepth(unsigned int fourcc)
{
	switch (fourcc) {
	case V4L2_PIX_FMT_SBGGR8:
	case V4L2_PIX_FMT_SGBRG8:
	case V4L2_PIX_FMT_SGRBG8:
	case V4L2_PIX_FMT_SRGGB8:
		return 8;
	case V4L2_PIX_FMT_SBGGR12:
	case V4L2_PIX_FMT_SGBRG12:
	case V4L2_PIX_FMT_SGRBG12:
	case V4L2_PIX_FMT_SRGGB12:
		return 12;
	default:
		return 10;
	}
}

/* ------------------------------------------------------------------ */
/* CPI raw capture: plain V4L2 mmap loop                               */
/* ------------------------------------------------------------------ */

class RawCapture
{
public:
	~RawCapture() { stop(); }

	bool open(const Options &opt)
	{
		opt_ = opt;
		fd_ = ::open(opt.rawDev.c_str(), O_RDWR | O_NONBLOCK);
		if (fd_ < 0) {
			perror("raw: open");
			return false;
		}

		unsigned int fourcc = fourccFromString(opt.rawFormat);
		if (!fourcc) {
			fprintf(stderr, "raw: bad pixel format '%s' (need 4 characters)\n",
				opt.rawFormat.c_str());
			return false;
		}

		struct v4l2_format fmt = {};
		fmt.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
		if (ioctl(fd_, VIDIOC_G_FMT, &fmt) < 0) {
			perror("raw: VIDIOC_G_FMT");
			return false;
		}

		/*
		 * The CPI sink format is the sensor output. With the ISP stream
		 * running, S_FMT with another size would reprogram the sensor
		 * under libcamera, so a different size is an error. Without the
		 * ISP stream the node owns the sensor and may set it.
		 */
		if (opt.rawWidth && opt.rawHeight &&
		    (fmt.fmt.pix.width != opt.rawWidth ||
		     fmt.fmt.pix.height != opt.rawHeight)) {
			if (opt.useIsp) {
				fprintf(stderr,
					"raw: the sensor sends %ux%u, not the requested %ux%u.\n"
					"     The raw size is the sensor mode that libcamera selected.\n",
					fmt.fmt.pix.width, fmt.fmt.pix.height,
					opt.rawWidth, opt.rawHeight);
				return false;
			}
			fmt.fmt.pix.width = opt.rawWidth;
			fmt.fmt.pix.height = opt.rawHeight;
		}

		fmt.fmt.pix.pixelformat = fourcc;
		if (ioctl(fd_, VIDIOC_S_FMT, &fmt) < 0) {
			perror("raw: VIDIOC_S_FMT");
			return false;
		}
		if (fmt.fmt.pix.pixelformat != fourcc) {
			fprintf(stderr,
				"raw: the node uses '%.4s', not '%s'. The CPI format follows the "
				"sensor mode; -F selects the raw Bayer format, e.g. BA10\n",
				reinterpret_cast<char *>(&fmt.fmt.pix.pixelformat),
				opt.rawFormat.c_str());
			return false;
		}
		if (opt.rawWidth && opt.rawHeight &&
		    (fmt.fmt.pix.width != opt.rawWidth ||
		     fmt.fmt.pix.height != opt.rawHeight)) {
			fprintf(stderr,
				"raw: the CPI is %ux%u, not the requested %ux%u: the sensor "
				"does not offer that mode\n",
				fmt.fmt.pix.width, fmt.fmt.pix.height, opt.rawWidth,
				opt.rawHeight);
			return false;
		}
		width_ = fmt.fmt.pix.width;
		height_ = fmt.fmt.pix.height;
		fprintf(stderr, "raw: %ux%u %.4s stride %u size %u\n", width_,
			height_, reinterpret_cast<char *>(&fmt.fmt.pix.pixelformat),
			fmt.fmt.pix.bytesperline, fmt.fmt.pix.sizeimage);

		struct v4l2_requestbuffers req = {};
		req.count = 4;
		req.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
		req.memory = V4L2_MEMORY_MMAP;
		if (ioctl(fd_, VIDIOC_REQBUFS, &req) < 0) {
			perror("raw: VIDIOC_REQBUFS");
			return false;
		}

		for (unsigned int i = 0; i < req.count; i++) {
			struct v4l2_buffer buf = {};
			buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
			buf.memory = V4L2_MEMORY_MMAP;
			buf.index = i;
			if (ioctl(fd_, VIDIOC_QUERYBUF, &buf) < 0) {
				perror("raw: VIDIOC_QUERYBUF");
				return false;
			}
			void *p = mmap(nullptr, buf.length, PROT_READ | PROT_WRITE,
				       MAP_SHARED, fd_, buf.m.offset);
			if (p == MAP_FAILED) {
				perror("raw: mmap");
				return false;
			}
			maps_.push_back({ p, buf.length });
			if (ioctl(fd_, VIDIOC_QBUF, &buf) < 0) {
				perror("raw: VIDIOC_QBUF");
				return false;
			}
		}

		out_ = fopen(opt.rawFile.c_str(), "wb");
		if (!out_) {
			perror("raw: open output");
			return false;
		}
		return true;
	}

	bool start()
	{
		enum v4l2_buf_type type = V4L2_BUF_TYPE_VIDEO_CAPTURE;

		if (ioctl(fd_, VIDIOC_STREAMON, &type) < 0) {
			perror("raw: VIDIOC_STREAMON");
			return false;
		}
		streaming_ = true;
		thread_ = std::thread(&RawCapture::loop, this);
		return true;
	}

	/*
	 * Wait until the requested frames are captured (or capture failed).
	 * The thread keeps cycling buffers afterwards, until stop(): a CPI
	 * with no free raw buffer stalls and starves the ISP stream, whose
	 * stop then times out waiting for a frame end.
	 */
	void waitDone()
	{
		while (!done_)
			usleep(10000);
	}

	void join()
	{
		if (thread_.joinable())
			thread_.join();
	}

	void stop()
	{
		quit_ = true;
		join();
		if (streaming_) {
			enum v4l2_buf_type type = V4L2_BUF_TYPE_VIDEO_CAPTURE;

			ioctl(fd_, VIDIOC_STREAMOFF, &type);
			streaming_ = false;
		}
		for (auto &m : maps_)
			munmap(m.first, m.second);
		maps_.clear();
		if (out_) {
			fclose(out_);
			out_ = nullptr;
		}
		if (fd_ >= 0) {
			close(fd_);
			fd_ = -1;
		}
	}

	unsigned int captured() const { return captured_; }
	const std::vector<std::pair<unsigned int, uint64_t>> &stamps() const
	{
		return stamps_;
	}

private:
	void loop()
	{
		struct pollfd pfd = { fd_, POLLIN, 0 };

		while (!quit_) {
			int r = poll(&pfd, 1, 2000);
			if (r < 0) {
				perror("raw: poll");
				break;
			}
			if (r == 0) {
				fprintf(stderr, "raw: timeout waiting for a frame\n");
				break;
			}

			struct v4l2_buffer buf = {};
			buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
			buf.memory = V4L2_MEMORY_MMAP;
			if (ioctl(fd_, VIDIOC_DQBUF, &buf) < 0) {
				if (errno == EAGAIN)
					continue;
				perror("raw: VIDIOC_DQBUF");
				break;
			}

			if (captured_ >= opt_.frames) {
				/* Extra frame: only keep the CPI supplied with buffers. */
				if (ioctl(fd_, VIDIOC_QBUF, &buf) < 0)
					break;
				continue;
			}

			uint64_t ts = (uint64_t)buf.timestamp.tv_sec * 1000000000ULL +
				      (uint64_t)buf.timestamp.tv_usec * 1000ULL;

			fprintf(stderr, "raw:  frame %u seq %u bytes %u ts %llu%s\n",
				captured_.load(), buf.sequence, buf.bytesused,
				(unsigned long long)ts,
				(buf.flags & V4L2_BUF_FLAG_ERROR) ? " (error)" : "");
			if (!(buf.flags & V4L2_BUF_FLAG_ERROR))
				stamps_.push_back({ captured_.load(), ts });
			if (!(buf.flags & V4L2_BUF_FLAG_ERROR))
				writeAll(maps_[buf.index].first, buf.bytesused, out_, "raw");
			captured_++;
			if (captured_ >= opt_.frames)
				done_ = true;

			if (ioctl(fd_, VIDIOC_QBUF, &buf) < 0) {
				perror("raw: VIDIOC_QBUF");
				break;
			}
		}
		done_ = true;
	}

	Options opt_;
	int fd_ = -1;
	FILE *out_ = nullptr;
	unsigned int width_ = 0, height_ = 0;
	std::vector<std::pair<void *, size_t>> maps_;
	std::vector<std::pair<unsigned int, uint64_t>> stamps_;
	std::thread thread_;
	std::atomic<bool> quit_{ false };
	std::atomic<bool> done_{ false };
	std::atomic<unsigned int> captured_{ 0 };
	bool streaming_ = false;
};

/* ------------------------------------------------------------------ */
/* ISP capture: libcamera                                              */
/* ------------------------------------------------------------------ */

class IspCapture
{
public:
	bool open(const Options &opt)
	{
		opt_ = opt;

		cm_ = std::make_unique<CameraManager>();
		if (cm_->start()) {
			fprintf(stderr, "isp: failed to start the camera manager\n");
			return false;
		}
		if (cm_->cameras().size() <= opt.camIndex) {
			fprintf(stderr, "isp: camera %u not found\n", opt.camIndex);
			return false;
		}
		camera_ = cm_->cameras()[opt.camIndex];
		if (camera_->acquire()) {
			fprintf(stderr, "isp: failed to acquire the camera\n");
			return false;
		}

		/* A Bayer format is raw from the ISP's main path (no processing). */
		const bool ispRaw = isBayerName(opt.ispFormat);

		config_ = camera_->generateConfiguration(
			{ ispRaw ? StreamRole::Raw : StreamRole::Viewfinder });
		if (!config_ || config_->empty())
			return false;

		PixelFormat pf = PixelFormat::fromString(opt.ispFormat);
		if (!pf.isValid()) {
			fprintf(stderr, "isp: unknown pixel format '%s'\n",
				opt.ispFormat.c_str());
			return false;
		}

		StreamConfiguration &sc = config_->at(0);
		sc.size = Size(opt.ispWidth, opt.ispHeight);
		sc.pixelFormat = pf;

		/*
		 * Ask for a specific sensor mode when a raw size is given, so
		 * the raw frames can be full size while the ISP output is
		 * scaled down. Without it, libcamera picks the mode from the
		 * ISP stream size alone. Pipelines that ignore this leave the
		 * choice to libcamera, and the raw node then reports a size
		 * mismatch.
		 */
		if (opt.rawWidth && opt.rawHeight) {
			SensorConfiguration sensorCfg;

			sensorCfg.bitDepth = rawBitDepth(fourccFromString(opt.rawFormat));
			sensorCfg.outputSize = Size(opt.rawWidth, opt.rawHeight);
			config_->sensorConfig = sensorCfg;
		}

		if (config_->validate() == CameraConfiguration::Invalid) {
			fprintf(stderr, "isp: invalid configuration\n");
			return false;
		}
		if (sc.pixelFormat != pf || sc.size != Size(opt.ispWidth, opt.ispHeight))
			fprintf(stderr,
				"isp: libcamera adjusted the request to %s (raw formats keep "
				"the sensor size; the ISP cannot scale them)\n",
				sc.toString().c_str());
		if (camera_->configure(config_.get())) {
			fprintf(stderr, "isp: failed to configure the camera\n");
			return false;
		}
		fprintf(stderr, "isp: %s\n", sc.toString().c_str());

		stream_ = sc.stream();
		allocator_ = std::make_unique<FrameBufferAllocator>(camera_);
		if (allocator_->allocate(stream_) < 0) {
			fprintf(stderr, "isp: failed to allocate buffers\n");
			return false;
		}

		for (const auto &fb : allocator_->buffers(stream_)) {
			std::unique_ptr<Request> req = camera_->createRequest();
			if (!req || req->addBuffer(stream_, fb.get()) < 0)
				return false;
			requests_.push_back(std::move(req));

			/*
			 * One mapping per plane. The planes of a frame usually
			 * share one dmabuf, with the chroma plane at an offset
			 * inside it, so map from the start and add the offset.
			 */
			for (unsigned int i = 0; i < fb->planes().size(); i++) {
				const FrameBuffer::Plane &plane = fb->planes()[i];
				size_t offset =
					plane.offset == FrameBuffer::Plane::kInvalidOffset
						? 0 : plane.offset;
				size_t len = offset + plane.length;
				void *p = mmap(nullptr, len, PROT_READ, MAP_SHARED,
					       plane.fd.get(), 0);
				if (p == MAP_FAILED) {
					perror("isp: mmap plane");
					return false;
				}
				maps_[{ fb.get(), i }] =
					{ p, len, static_cast<uint8_t *>(p) + offset };
			}
		}

		out_ = fopen(opt.ispFile.c_str(), "wb");
		if (!out_) {
			perror("isp: open output");
			return false;
		}

		camera_->requestCompleted.connect(this, &IspCapture::requestComplete);
		return true;
	}

	bool start()
	{
		if (camera_->start()) {
			fprintf(stderr, "isp: failed to start the camera\n");
			return false;
		}
		for (auto &r : requests_)
			if (camera_->queueRequest(r.get()))
				return false;
		return true;
	}

	/* Block until the requested number of frames, or a timeout. */
	bool wait()
	{
		std::unique_lock<std::mutex> lk(mtx_);

		return cv_.wait_for(lk, std::chrono::seconds(30),
				    [&] { return done_; });
	}

	void stop()
	{
		if (camera_) {
			camera_->stop();
			camera_->requestCompleted.disconnect(this);
		}
		for (auto &m : maps_)
			munmap(m.second.base, m.second.len);
		maps_.clear();
		if (out_) {
			fclose(out_);
			out_ = nullptr;
		}
		/* Drop every reference to the camera before the manager stops. */
		requests_.clear();
		allocator_.reset();
		config_.reset();
		if (camera_)
			camera_->release();
		camera_.reset();
		if (cm_)
			cm_->stop();
	}

	unsigned int captured() const { return captured_; }
	const std::vector<std::pair<unsigned int, uint64_t>> &stamps() const
	{
		return stamps_;
	}

private:
	void requestComplete(Request *request)
	{
		if (request->status() == Request::RequestCancelled)
			return;

		FrameBuffer *fb = request->buffers().at(stream_);
		const FrameMetadata &md = fb->metadata();
		size_t total = 0;

		for (const auto &p : md.planes())
			total += p.bytesused;

		fprintf(stderr, "isp:  frame %u seq %u bytes %zu ts %llu%s\n",
			captured_, md.sequence, total,
			(unsigned long long)md.timestamp,
			md.status == FrameMetadata::FrameSuccess ? "" : " (error)");

		if (md.status == FrameMetadata::FrameSuccess) {
			stamps_.push_back({ captured_, md.timestamp });
			for (unsigned int i = 0; i < md.planes().size(); i++) {
				auto &m = maps_[{ fb, i }];

				if (!writeAll(m.data, md.planes()[i].bytesused, out_,
					      "isp"))
					break;
			}
		}

		captured_++;
		if (captured_ >= opt_.frames) {
			std::lock_guard<std::mutex> lk(mtx_);

			done_ = true;
			cv_.notify_all();
			return;
		}

		request->reuse(Request::ReuseBuffers);
		camera_->queueRequest(request);
	}

	Options opt_;
	std::unique_ptr<CameraManager> cm_;
	std::shared_ptr<Camera> camera_;
	std::unique_ptr<CameraConfiguration> config_;
	std::unique_ptr<FrameBufferAllocator> allocator_;
	std::vector<std::unique_ptr<Request>> requests_;
	struct PlaneMap {
		void *base;
		size_t len;
		uint8_t *data;
	};
	std::map<std::pair<FrameBuffer *, unsigned int>, PlaneMap> maps_;
	std::vector<std::pair<unsigned int, uint64_t>> stamps_;
	Stream *stream_ = nullptr;
	FILE *out_ = nullptr;
	std::mutex mtx_;
	std::condition_variable cv_;
	bool done_ = false;
	unsigned int captured_ = 0;
};

/*
 * Pair each raw frame with the ISP frame closest in time. Both timestamps are
 * CLOCK_MONOTONIC and are taken near the end of the frame, so frames of the
 * same exposure land within a few milliseconds of each other, while
 * neighbouring frames are one frame period (tens of ms) apart.
 */
static void reportPairs(const std::vector<std::pair<unsigned int, uint64_t>> &isp,
			const std::vector<std::pair<unsigned int, uint64_t>> &raw)
{
	if (isp.empty() || raw.empty())
		return;

	uint64_t period = 0;

	if (raw.size() > 1)
		period = (raw[raw.size() - 1].second - raw[0].second) /
			 (raw.size() - 1);
	else if (isp.size() > 1)
		period = (isp[isp.size() - 1].second - isp[0].second) /
			 (isp.size() - 1);

	fprintf(stderr, "pairs (raw frame -> nearest isp frame, frame period %.1f ms):\n",
		period / 1e6);
	for (const auto &r : raw) {
		const std::pair<unsigned int, uint64_t> *best = nullptr;
		int64_t bestDelta = 0;

		for (const auto &i : isp) {
			int64_t d = (int64_t)i.second - (int64_t)r.second;

			if (!best || llabs(d) < llabs(bestDelta)) {
				best = &i;
				bestDelta = d;
			}
		}

		bool same = !period || llabs(bestDelta) < (int64_t)(period / 2);

		fprintf(stderr, "  raw %u <-> isp %u  delta %+.2f ms  %s\n", r.first,
			best->first, bestDelta / 1e6,
			same ? "same frame" : "DIFFERENT frames");
	}
}

static void usage(const char *prog, FILE *out)
{
	fprintf(out,
		"%s - capture ISP (libcamera) and CPI raw frames at the same time\n"
		"\n"
		"usage: %s [options]\n"
		"\n"
		"General:\n"
		"  -n, --frames N          frames to capture from each stream (10)\n"
		"  -c, --camera N          libcamera camera index (0)\n"
		"      --no-isp            capture only from the CPI node\n"
		"      --no-raw            capture only from the ISP (libcamera)\n"
		"      --raw-first         start the CPI raw node before the ISP stream\n"
		"                          (default: the ISP stream first, then the raw node)\n"
		"  -h, --help              show this help and exit\n"
		"\n"
		"ISP stream (processed, scaled by the ISP resizer):\n"
		"  -s, --isp-size WxH      output size (1296x972)\n"
		"  -f, --isp-format FMT    libcamera pixel format, e.g. NV12, YUYV (NV12)\n"
		"  -i, --isp-out FILE      output file (isp_out.yuv)\n"
		"      A Bayer format such as SGRBG10 captures raw from the ISP itself.\n"
		"\n"
		"CPI raw stream (unprocessed, sensor size):\n"
		"  -S, --raw-size WxH      sensor mode to capture. Default: the mode\n"
		"                          libcamera picks for the ISP stream\n"
		"  -F, --raw-format FOURCC V4L2 fourcc, 4 characters, e.g. BA10 (BA10)\n"
		"  -r, --raw-dev DEV       CPI video node (/dev/video0)\n"
		"  -o, --raw-out FILE      output file (cpi_out.raw)\n"
		"\n"
		"Notes:\n"
		"  - The CPI cannot resize. The raw size is the size the sensor sends, so\n"
		"    -S selects the sensor mode and the ISP scales from it to -s. If the\n"
		"    mode cannot be selected, the tool reports the real sensor size and\n"
		"    stops; it never reprograms the sensor under the ISP stream.\n"
		"  - By default the ISP stream starts first and the CPI raw node joins it\n"
		"    on the next frame. --raw-first reverses that. The CPI is armed by\n"
		"    whichever starts first; if one order fails, try the other.\n"
		"  - Each frame prints its sequence number (isp: / raw:) to stderr. Use\n"
		"    them to match the two streams and to spot dropped frames.\n"
		"  - Output is the plain frame data, one frame after another. A frame in\n"
		"    a 10-bit BA10 file takes width * height * 2 bytes; NV12 takes\n"
		"    width * height * 3 / 2.\n"
		"  - Find the CPI node with 'v4l2-ctl --list-devices' or 'media-ctl -p'.\n"
		"\n"
		"Examples:\n"
		"  %s -n 10\n"
		"      NV12 1296x972 from the ISP and BA10 from the CPI, 10 frames each\n"
		"  %s -s 640x480 -f NV12 -S 1296x972 -F BA10 -n 20 -r /dev/video1\n"
		"      scaled NV12 640x480 from the ISP, full size raw from the CPI\n"
		"  %s --no-isp -S 1296x972 -n 5 -o tp.raw\n"
		"      raw frames only\n"
		"  %s --no-raw -f SGRBG10 -s 1296x972 -n 3 -i isp_raw.raw\n"
		"      raw frames from the ISP itself (the CPI node is not used)\n",
		prog, prog, prog, prog, prog, prog);
}

int main(int argc, char **argv)
{
	static const struct option longopts[] = {
		{ "frames", required_argument, nullptr, 'n' },
		{ "camera", required_argument, nullptr, 'c' },
		{ "no-isp", no_argument, nullptr, 1 },
		{ "no-raw", no_argument, nullptr, 2 },
		{ "raw-first", no_argument, nullptr, 3 },
		{ "isp-size", required_argument, nullptr, 's' },
		{ "isp-format", required_argument, nullptr, 'f' },
		{ "isp-out", required_argument, nullptr, 'i' },
		{ "raw-size", required_argument, nullptr, 'S' },
		{ "raw-format", required_argument, nullptr, 'F' },
		{ "raw-dev", required_argument, nullptr, 'r' },
		{ "raw-out", required_argument, nullptr, 'o' },
		{ "help", no_argument, nullptr, 'h' },
		{ nullptr, 0, nullptr, 0 },
	};
	Options opt;
	int c;

	while ((c = getopt_long(argc, argv, "n:c:s:f:i:S:F:r:o:h", longopts,
				nullptr)) != -1) {
		switch (c) {
		case 'n': opt.frames = atoi(optarg); break;
		case 'c': opt.camIndex = atoi(optarg); break;
		case 1: opt.useIsp = false; break;
		case 2: opt.useRaw = false; break;
		case 3: opt.rawFirst = true; break;
		case 's':
			if (!parseSize(optarg, &opt.ispWidth, &opt.ispHeight)) {
				fprintf(stderr, "bad --isp-size '%s'\n", optarg);
				return 1;
			}
			break;
		case 'f': opt.ispFormat = optarg; break;
		case 'i': opt.ispFile = optarg; break;
		case 'S':
			if (!parseSize(optarg, &opt.rawWidth, &opt.rawHeight)) {
				fprintf(stderr, "bad --raw-size '%s'\n", optarg);
				return 1;
			}
			break;
		case 'F': opt.rawFormat = optarg; break;
		case 'r': opt.rawDev = optarg; break;
		case 'o': opt.rawFile = optarg; break;
		case 'h': usage(argv[0], stdout); return 0;
		default: usage(argv[0], stderr); return 1;
		}
	}

	if (!opt.useIsp && !opt.useRaw) {
		fprintf(stderr, "nothing to capture\n");
		return 1;
	}
	if (!opt.frames) {
		fprintf(stderr, "--frames must be at least 1\n");
		return 1;
	}

	IspCapture isp;
	RawCapture raw;

	/* Failures after the camera is acquired must release it. */
	auto fail = [&]() {
		raw.stop();
		if (opt.useIsp)
			isp.stop();
		return 1;
	};

	/* libcamera first: configure() fixes the sensor format. */
	if (opt.useIsp && !isp.open(opt))
		return fail();
	if (opt.useRaw && !raw.open(opt))
		return fail();

	if (opt.rawFirst) {
		if (opt.useRaw && !raw.start())
			return fail();
		if (opt.useIsp && !isp.start())
			return fail();
	} else {
		if (opt.useIsp && !isp.start())
			return fail();
		if (opt.useRaw && !raw.start())
			return fail();
	}

	bool ok = true;

	if (opt.useIsp)
		ok = isp.wait();
	if (opt.useRaw)
		raw.waitDone();
	if (opt.useIsp)
		isp.stop();
	raw.stop();

	if (opt.useIsp && opt.useRaw)
		reportPairs(isp.stamps(), raw.stamps());

	fprintf(stderr, "done: isp %u frames (%s), raw %u frames\n",
		isp.captured(), ok ? "ok" : "timeout", raw.captured());
	return ok ? 0 : 1;
}
