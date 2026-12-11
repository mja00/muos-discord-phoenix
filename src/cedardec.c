// H.264 decoder on the H700's video engine (Allwinner Cedar) for Phoenix's video player.
//
// Phoenix decodes video only with GStreamer hardware decoders it knows by name, or with its own
// OpenH264, which manages about 6 fps at 1080p on the H700's CPU. This plugin registers the engine as
// v4l2slh264dec (plugin v4l2codecs), a name Phoenix accepts, and drives it through Allwinner's
// libcedarc. The engine also scales pictures down as it decodes, so the CPU only copies a picture
// about the size of the screen out of the engine's tiled format into NV12.

#include <gst/gst.h>
#include <gst/video/video.h>
#include <stdlib.h>
#include <string.h>

#include "memoryAdapter.h"
#include "vdecoder.h"

GST_DEBUG_CATEGORY_STATIC(cedardec_debug);
#define GST_CAT_DEFAULT cedardec_debug

// Pictures the engine produced but nothing asked for: an error frame, or a frame the stream skipped.
#define STALE_FRAMES 16
#define TILE 32

typedef struct {
	GstVideoDecoder parent;
	VideoDecoder *dec;
	struct ScMemOpsS *memops;
	GstVideoCodecState *input_state;
	int scale;  // the engine scales by 1 / 2^scale
	int out_w, out_h;
} CedarDec;

typedef struct {
	GstVideoDecoderClass parent_class;
} CedarDecClass;

G_DEFINE_TYPE(CedarDec, cedar_dec, GST_TYPE_VIDEO_DECODER)

static GstStaticPadTemplate sink_template = GST_STATIC_PAD_TEMPLATE(
    "sink", GST_PAD_SINK, GST_PAD_ALWAYS,
    GST_STATIC_CAPS("video/x-h264, stream-format=(string)byte-stream, alignment=(string)au, "
                    "profile=(string){ constrained-baseline, baseline, main, high, progressive-high, constrained-high }, "
                    "width=(int)[ 16, 4096 ], height=(int)[ 16, 2304 ]"));
static GstStaticPadTemplate src_template =
    GST_STATIC_PAD_TEMPLATE("src", GST_PAD_SRC, GST_PAD_ALWAYS, GST_STATIC_CAPS(GST_VIDEO_CAPS_MAKE("NV12")));

// Largest output side the engine scales down to: the screen's, read from PHOENIX_VIDEO_MAX_SIZE.
static int max_output_size(void) {
	const char *env = g_getenv("PHOENIX_VIDEO_MAX_SIZE");
	int size = env ? atoi(env) : 0;
	return size > 0 ? size : 640;
}

// Smallest power-of-two reduction (up to 1/8) that keeps both sides at least the screen's size.
static int pick_scale(int width, int height) {
	int target = max_output_size(), scale = 0;
	while (scale < 3 && (width >> (scale + 1)) >= target && (height >> (scale + 1)) >= target * 9 / 16) scale++;
	return scale;
}

static void close_engine(CedarDec *self) {
	if (self->dec) DestroyVideoDecoder(self->dec);
	self->dec = NULL;
	if (self->memops) CdcMemClose(self->memops);
	self->memops = NULL;
}

static gboolean open_engine(CedarDec *self, int width, int height) {
	close_engine(self);
	static GOnce plugins = G_ONCE_INIT;
	g_once(&plugins, (GThreadFunc)AddVDPlugin, NULL);
	self->dec = CreateVideoDecoder();
	if (!self->dec) return FALSE;
	VideoStreamInfo info = {0};
	info.eCodecFormat = VIDEO_CODEC_FORMAT_H264;
	info.nWidth = width;
	info.nHeight = height;
	info.bIsFramePackage = 1;
	VConfig config = {0};
	config.eOutputPixelFormat = PIXEL_FORMAT_NV12;
	config.nVbvBufferSize = 4 * 1024 * 1024;
	config.bDispErrorFrame = 1;
	self->scale = pick_scale(width, height);
	if (self->scale) {
		config.bScaleDownEn = 1;
		config.nHorizonScaleDownRatio = self->scale;
		config.nVerticalScaleDownRatio = self->scale;
	}
	self->memops = MemAdapterGetOpsS();
	CdcMemOpen(self->memops);
	config.memops = self->memops;
	if (InitializeVideoDecoder(self->dec, &info, &config) != 0) {
		close_engine(self);
		return FALSE;
	}
	GST_INFO_OBJECT(self, "engine open for %dx%d, scaling by 1/%d", width, height, 1 << self->scale);
	return TRUE;
}

static gboolean cedar_dec_stop(GstVideoDecoder *decoder) {
	CedarDec *self = (CedarDec *)decoder;
	close_engine(self);
	g_clear_pointer(&self->input_state, gst_video_codec_state_unref);
	self->out_w = self->out_h = 0;
	return TRUE;
}

static gboolean cedar_dec_set_format(GstVideoDecoder *decoder, GstVideoCodecState *state) {
	CedarDec *self = (CedarDec *)decoder;
	g_clear_pointer(&self->input_state, gst_video_codec_state_unref);
	self->input_state = gst_video_codec_state_ref(state);
	if (!open_engine(self, GST_VIDEO_INFO_WIDTH(&state->info), GST_VIDEO_INFO_HEIGHT(&state->info))) {
		GST_ELEMENT_ERROR(self, RESOURCE, OPEN_READ, ("The video engine could not be opened."), (NULL));
		return FALSE;
	}
	return TRUE;
}

// Copies one plane out of the engine's 32x32 tiles (rows of tiles, each tile 32 rows of 32 bytes).
static void detile(guint8 *dst, int dst_stride, const guint8 *src, int src_stride, int x0, int y0, int width,
                   int height) {
	int tiles_per_row = (src_stride + TILE - 1) / TILE;
	for (int y = 0; y < height; y++) {
		int sy = y0 + y;
		const guint8 *row = src + (size_t)(sy / TILE) * tiles_per_row * TILE * TILE + (sy % TILE) * TILE;
		guint8 *out = dst + (size_t)y * dst_stride;
		int x = 0;
		while (x < width) {
			int sx = x0 + x, in_tile = sx % TILE, n = MIN(TILE - in_tile, width - x);
			memcpy(out + x, row + (size_t)(sx / TILE) * TILE * TILE + in_tile, n);
			x += n;
		}
	}
}

static GstFlowReturn push_picture(CedarDec *self, VideoPicture *picture) {
	GstVideoDecoder *decoder = GST_VIDEO_DECODER(self);
	GstVideoCodecFrame *frame = gst_video_decoder_get_frame(decoder, (int)picture->nPts);
	if (!frame) return GST_FLOW_OK;

	int width = picture->nRightOffset - picture->nLeftOffset, height = picture->nBottomOffset - picture->nTopOffset;
	if (width <= 0 || height <= 0) width = picture->nWidth, height = picture->nHeight;
	width &= ~1;
	height &= ~1;
	if (width != self->out_w || height != self->out_h) {
		GstVideoCodecState *out =
		    gst_video_decoder_set_output_state(decoder, GST_VIDEO_FORMAT_NV12, width, height, self->input_state);
		gst_video_codec_state_unref(out);
		if (!gst_video_decoder_negotiate(decoder)) {
			gst_video_decoder_drop_frame(decoder, frame);
			return GST_FLOW_NOT_NEGOTIATED;
		}
		self->out_w = width;
		self->out_h = height;
	}

	GstFlowReturn ret = gst_video_decoder_allocate_output_frame(decoder, frame);
	if (ret != GST_FLOW_OK) {
		gst_video_decoder_drop_frame(decoder, frame);
		return ret;
	}
	GstVideoCodecState *state = gst_video_decoder_get_output_state(decoder);
	GstVideoFrame out;
	if (!gst_video_frame_map(&out, &state->info, frame->output_buffer, GST_MAP_WRITE)) {
		gst_video_codec_state_unref(state);
		gst_video_decoder_drop_frame(decoder, frame);
		return GST_FLOW_ERROR;
	}
	int stride = picture->nLineStride, rows = (picture->nHeight + TILE - 1) / TILE * TILE;
	// The engine wrote the picture behind the CPU's cache.
	CdcMemFlushCache(self->memops, picture->pData0, stride * rows);
	CdcMemFlushCache(self->memops, picture->pData1, stride * rows / 2);
	detile(GST_VIDEO_FRAME_PLANE_DATA(&out, 0), GST_VIDEO_FRAME_PLANE_STRIDE(&out, 0), (guint8 *)picture->pData0, stride,
	       picture->nLeftOffset, picture->nTopOffset, width, height);
	detile(GST_VIDEO_FRAME_PLANE_DATA(&out, 1), GST_VIDEO_FRAME_PLANE_STRIDE(&out, 1), (guint8 *)picture->pData1, stride,
	       picture->nLeftOffset & ~1, picture->nTopOffset / 2, width, height / 2);
	gst_video_frame_unmap(&out);
	gst_video_codec_state_unref(state);
	return gst_video_decoder_finish_frame(decoder, frame);
}

// Hands every finished picture downstream and drops frames that will never get one.
static GstFlowReturn drain_pictures(CedarDec *self) {
	GstFlowReturn ret = GST_FLOW_OK;
	VideoPicture *picture;
	while ((picture = RequestPicture(self->dec, 0))) {
		gint64 number = picture->nPts;
		GstFlowReturn pushed = push_picture(self, picture);
		ReturnPicture(self->dec, picture);
		if (pushed != GST_FLOW_OK) ret = pushed;
		GList *frames = gst_video_decoder_get_frames(GST_VIDEO_DECODER(self));
		for (GList *l = frames; l; l = l->next) {
			GstVideoCodecFrame *frame = l->data;
			if ((gint64)frame->system_frame_number < number - STALE_FRAMES)
				gst_video_decoder_drop_frame(GST_VIDEO_DECODER(self), gst_video_codec_frame_ref(frame));
		}
		g_list_free_full(frames, (GDestroyNotify)gst_video_codec_frame_unref);
	}
	return ret;
}

static GstFlowReturn decode(CedarDec *self, int end_of_stream) {
	GstFlowReturn ret = GST_FLOW_OK;
	for (int i = 0; i < 64; i++) {
		int result = DecodeVideoStream(self->dec, end_of_stream, 0, 0, 0);
		GstFlowReturn drained = drain_pictures(self);
		if (drained != GST_FLOW_OK) ret = drained;
		if (result < 0) {
			GST_WARNING_OBJECT(self, "decoding failed: %d", result);
			break;
		}
		if (result == VDECODE_RESULT_RESOLUTION_CHANGE) {
			if (!open_engine(self, GST_VIDEO_INFO_WIDTH(&self->input_state->info),
			                 GST_VIDEO_INFO_HEIGHT(&self->input_state->info)))
				return GST_FLOW_ERROR;
			break;
		}
		if (result == VDECODE_RESULT_NO_BITSTREAM && (!end_of_stream || ValidPictureNum(self->dec, 0) == 0)) break;
		// Asking again right after a picture only finds the stream buffer empty, which costs a wait.
		if (!end_of_stream && (result == VDECODE_RESULT_FRAME_DECODED || result == VDECODE_RESULT_KEYFRAME_DECODED))
			break;
	}
	return ret;
}

static GstFlowReturn cedar_dec_handle_frame(GstVideoDecoder *decoder, GstVideoCodecFrame *frame) {
	CedarDec *self = (CedarDec *)decoder;
	if (!self->dec) {
		gst_video_decoder_drop_frame(decoder, frame);
		return GST_FLOW_NOT_NEGOTIATED;
	}
	GstMapInfo map;
	if (!gst_buffer_map(frame->input_buffer, &map, GST_MAP_READ)) {
		gst_video_decoder_drop_frame(decoder, frame);
		return GST_FLOW_ERROR;
	}
	char *buf0, *buf1;
	int size0, size1, tries = 0;
	// The stream buffer is full until the engine decodes what is already in it.
	while (RequestVideoStreamBuffer(self->dec, map.size, &buf0, &size0, &buf1, &size1, 0) != 0 ||
	       (gsize)(size0 + size1) < map.size) {
		if (++tries > 8) {
			gst_buffer_unmap(frame->input_buffer, &map);
			gst_video_decoder_drop_frame(decoder, frame);
			return GST_FLOW_OK;
		}
		decode(self, 0);
	}
	int first = MIN((gsize)size0, map.size);
	memcpy(buf0, map.data, first);
	if (map.size > (gsize)first) memcpy(buf1, map.data + first, map.size - first);
	VideoStreamDataInfo data = {0};
	data.pData = buf0;
	data.nLength = map.size;
	data.bIsFirstPart = 1;
	data.bIsLastPart = 1;
	data.nPts = frame->system_frame_number;  // pictures carry it back so they find their frame
	data.bValid = 1;
	gst_buffer_unmap(frame->input_buffer, &map);
	SubmitVideoStreamData(self->dec, &data, 0);
	gst_video_codec_frame_unref(frame);
	return decode(self, 0);
}

static GstFlowReturn cedar_dec_drain(GstVideoDecoder *decoder) {
	CedarDec *self = (CedarDec *)decoder;
	return self->dec ? decode(self, 1) : GST_FLOW_OK;
}

static gboolean cedar_dec_flush(GstVideoDecoder *decoder) {
	CedarDec *self = (CedarDec *)decoder;
	if (self->dec) ResetVideoDecoder(self->dec);
	return TRUE;
}

static void cedar_dec_class_init(CedarDecClass *klass) {
	GstElementClass *element = GST_ELEMENT_CLASS(klass);
	GstVideoDecoderClass *decoder = GST_VIDEO_DECODER_CLASS(klass);
	gst_element_class_set_static_metadata(element, "Allwinner Cedar H.264 Video Decoder", "Codec/Decoder/Video/Hardware",
	                                      "Decodes H.264 on the Allwinner video engine",
	                                      "muos-discord-phoenix");
	gst_element_class_add_static_pad_template(element, &sink_template);
	gst_element_class_add_static_pad_template(element, &src_template);
	decoder->stop = cedar_dec_stop;
	decoder->set_format = cedar_dec_set_format;
	decoder->handle_frame = cedar_dec_handle_frame;
	decoder->drain = cedar_dec_drain;
	decoder->finish = cedar_dec_drain;
	decoder->flush = cedar_dec_flush;
}

static void cedar_dec_init(CedarDec *self) {
	gst_video_decoder_set_packetized(GST_VIDEO_DECODER(self), TRUE);
}

static gboolean plugin_init(GstPlugin *plugin) {
	GST_DEBUG_CATEGORY_INIT(cedardec_debug, "cedardec", 0, "Allwinner Cedar H.264 decoder");
	// Only where the engine exists, as GStreamer's own v4l2codecs registers only for real devices.
	if (!g_file_test("/dev/cedar_dev", G_FILE_TEST_EXISTS)) return TRUE;
	return gst_element_register(plugin, "v4l2slh264dec", GST_RANK_PRIMARY + 1, cedar_dec_get_type());
}

#define PACKAGE "muos-discord-phoenix"
GST_PLUGIN_DEFINE(GST_VERSION_MAJOR, GST_VERSION_MINOR, v4l2codecs, "Allwinner Cedar H.264 decoder", plugin_init, "1.0",
                  "LGPL", PACKAGE, "https://github.com/mja00/muos-discord-phoenix")
