/* Production GStreamer VA-API RTSP shim for cctv-lite (Blood port).
 *
 * Features:
 *  - Dynamic pad-added H.264 + H.265 VA-API decode (`vah264dec`/`vah265dec` + CPU fallback)
 *  - GPU tile-size downscaling via `vapostproc` (cuts 4x4 grid memory & GPU upload bandwidth 2x-4x)
 *  - Word-level BGRA -> RGBA swizzle (auto-vectorized SSE/AVX2) + RGBA zero-swizzle passthrough
 *  - Optional live audio playback (`decodebin ! audioconvert ! autoaudiosink`) in detail view
 *  - Digital zoom + pan crop/scale directly in C (`cctv_gst_copy_rgba_zoom`)
 *  - Instant 1-click PNG snapshot via libpng (`cctv_gst_save_png`)
 *  - Zero-transcode lossless MP4 recording (`cctv_gst_rec_start` / `cctv_gst_rec_stop`)
 *  - Non-blocking detached teardown worker so UI never stalls
 */
#include <gst/gst.h>
#include <gst/app/gstappsink.h>
#include <png.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <pthread.h>

typedef struct {
    GstElement *pipeline;
    GstElement *src;
    GstElement *sink;
    GstBus *bus;
    pthread_mutex_t lock;
    uint8_t *frame_rgba;
    uint32_t width;
    uint32_t height;
    uint32_t target_w;
    uint32_t target_h;
    uint64_t frame_seq;
    int use_vaapi;
    int enable_audio;
    int linked;
    int closing;
    int errored;
    char last_error[256];
} CctvGstPlayer;

typedef struct {
    GstElement *pipeline;
    GstElement *src;
    GstElement *mux;
    GstElement *sink;
    pthread_mutex_t lock;
    int linked;
    int closing;
} CctvGstRecorder;

static int g_gst_inited = 0;

int32_t cctv_gst_init(void) {
    if (!g_gst_inited) {
        gst_init(NULL, NULL);
        g_gst_inited = 1;
    }
    return 0;
}

static int factory_exists(const char *name) {
    GstElementFactory *f = gst_element_factory_find(name);
    if (f) {
        gst_object_unref(f);
        return 1;
    }
    return 0;
}

static GstFlowReturn on_new_sample(GstAppSink *appsink, gpointer user_data) {
    CctvGstPlayer *p = (CctvGstPlayer *)user_data;
    GstSample *sample = gst_app_sink_pull_sample(appsink);
    if (!sample) return GST_FLOW_OK;

    GstCaps *caps = gst_sample_get_caps(sample);
    GstBuffer *buf = gst_sample_get_buffer(sample);
    if (caps && buf) {
        GstStructure *st = gst_caps_get_structure(caps, 0);
        int w = 0, h = 0;
        if (gst_structure_get_int(st, "width", &w) && gst_structure_get_int(st, "height", &h) && w > 0 && h > 0) {
            GstMapInfo map;
            if (gst_buffer_map(buf, &map, GST_MAP_READ)) {
                size_t pixels = (size_t)w * (size_t)h;
                size_t needed = pixels * 4;
                if (map.size >= needed) {
                    pthread_mutex_lock(&p->lock);
                    if (p->width != (uint32_t)w || p->height != (uint32_t)h) {
                        free(p->frame_rgba);
                        p->frame_rgba = (uint8_t *)malloc(needed);
                        p->width = (uint32_t)w;
                        p->height = (uint32_t)h;
                    }
                    if (p->frame_rgba) {
                        const char *fmt = gst_structure_get_string(st, "format");
                        if (fmt && strcmp(fmt, "RGBA") == 0) {
                            memcpy(p->frame_rgba, map.data, needed);
                        } else {
                            const uint32_t *src32 = (const uint32_t *)map.data;
                            uint32_t *dst32 = (uint32_t *)p->frame_rgba;
                            for (size_t i = 0; i < pixels; i++) {
                                uint32_t px = src32[i];
                                dst32[i] = (px & 0x0000FF00u)
                                         | ((px & 0x00FF0000u) >> 16)
                                         | ((px & 0x000000FFu) << 16)
                                         | 0xFF000000u;
                            }
                        }
                        p->frame_seq++;
                    }
                    pthread_mutex_unlock(&p->lock);
                }
                gst_buffer_unmap(buf, &map);
            }
        }
    }
    gst_sample_unref(sample);
    return GST_FLOW_OK;
}

static void on_audio_dec_pad(GstElement *dec, GstPad *pad, gpointer user_data) {
    (void)dec;
    GstElement *conv = (GstElement *)user_data;
    GstPad *sink = gst_element_get_static_pad(conv, "sink");
    if (sink) {
        if (!gst_pad_is_linked(sink)) {
            gst_pad_link(pad, sink);
        }
        gst_object_unref(sink);
    }
}

static void link_audio_pad(CctvGstPlayer *p, GstPad *pad) {
    if (p->enable_audio) {
        GstElement *q = gst_element_factory_make("queue", NULL);
        GstElement *dec = gst_element_factory_make("decodebin", NULL);
        GstElement *conv = gst_element_factory_make("audioconvert", NULL);
        GstElement *res = gst_element_factory_make("audioresample", NULL);
        GstElement *asink = gst_element_factory_make("autoaudiosink", NULL);
        if (q && dec && conv && res && asink) {
            g_object_set(asink, "sync", FALSE, NULL);
            gst_bin_add_many(GST_BIN(p->pipeline), q, dec, conv, res, asink, NULL);
            gst_element_link_many(conv, res, asink, NULL);
            g_signal_connect(dec, "pad-added", G_CALLBACK(on_audio_dec_pad), conv);
            GstPad *qsink = gst_element_get_static_pad(q, "sink");
            if (qsink && gst_pad_link(pad, qsink) == GST_PAD_LINK_OK && gst_element_link(q, dec)) {
                gst_element_sync_state_with_parent(q);
                gst_element_sync_state_with_parent(dec);
                gst_element_sync_state_with_parent(conv);
                gst_element_sync_state_with_parent(res);
                gst_element_sync_state_with_parent(asink);
                gst_object_unref(qsink);
                return;
            }
            if (qsink) gst_object_unref(qsink);
        } else {
            if (q) gst_object_unref(q);
            if (dec) gst_object_unref(dec);
            if (conv) gst_object_unref(conv);
            if (res) gst_object_unref(res);
            if (asink) gst_object_unref(asink);
        }
    }
    GstElement *fake = gst_element_factory_make("fakesink", NULL);
    if (!fake) return;
    g_object_set(fake, "sync", FALSE, "async", FALSE, NULL);
    gst_bin_add(GST_BIN(p->pipeline), fake);
    GstPad *sink_pad = gst_element_get_static_pad(fake, "sink");
    if (sink_pad) {
        if (gst_pad_link(pad, sink_pad) == GST_PAD_LINK_OK) {
            gst_element_sync_state_with_parent(fake);
        }
        gst_object_unref(sink_pad);
    }
}

static void link_video_pad(CctvGstPlayer *p, GstPad *pad, const char *encoding) {
    int is_h265 = (encoding && (strcasecmp(encoding, "H265") == 0 || strcasecmp(encoding, "HEVC") == 0));
    const char *depay_name = is_h265 ? "rtph265depay" : "rtph264depay";
    const char *parse_name = is_h265 ? "h265parse" : "h264parse";
    const char *hw_dec_name = is_h265 ? "vah265dec" : "vah264dec";
    const char *sw_dec_name = is_h265 ? "avdec_h265" : "avdec_h264";

    int use_gpu = p->use_vaapi && factory_exists(hw_dec_name) && factory_exists("vapostproc");

    GstElement *depay = gst_element_factory_make(depay_name, NULL);
    GstElement *parse = gst_element_factory_make(parse_name, NULL);
    GstElement *dec = gst_element_factory_make(use_gpu ? hw_dec_name : sw_dec_name, NULL);
    GstElement *conv = gst_element_factory_make(use_gpu ? "vapostproc" : "videoconvert", NULL);
    GstElement *scale = (!use_gpu && p->target_w > 0 && p->target_h > 0) ? gst_element_factory_make("videoscale", NULL) : NULL;
    GstElement *capsf = gst_element_factory_make("capsfilter", NULL);

    if (!depay || !parse || !dec || !conv || !capsf) {
        snprintf(p->last_error, sizeof(p->last_error), "missing GStreamer element (%s/%s)", depay_name, use_gpu ? hw_dec_name : sw_dec_name);
        p->errored = 1;
        if (depay) gst_object_unref(depay);
        if (parse) gst_object_unref(parse);
        if (dec) gst_object_unref(dec);
        if (conv) gst_object_unref(conv);
        if (scale) gst_object_unref(scale);
        if (capsf) gst_object_unref(capsf);
        return;
    }

    g_object_set(parse, "config-interval", -1, NULL);
    char caps_str[128];
    if (p->target_w >= 160 && p->target_h >= 90) {
        snprintf(caps_str, sizeof(caps_str), "video/x-raw,format=BGRA,width=%u,height=%u", p->target_w, p->target_h);
    } else {
        snprintf(caps_str, sizeof(caps_str), "video/x-raw,format=BGRA");
    }
    GstCaps *out_caps = gst_caps_from_string(caps_str);
    g_object_set(capsf, "caps", out_caps, NULL);
    gst_caps_unref(out_caps);

    if (scale) {
        gst_bin_add_many(GST_BIN(p->pipeline), depay, parse, dec, conv, scale, capsf, NULL);
    } else {
        gst_bin_add_many(GST_BIN(p->pipeline), depay, parse, dec, conv, capsf, NULL);
    }

    GstPad *depay_sink = gst_element_get_static_pad(depay, "sink");
    int linked_ok = 0;
    if (depay_sink) {
        if (gst_pad_link(pad, depay_sink) == GST_PAD_LINK_OK) {
            if (scale) {
                linked_ok = gst_element_link_many(depay, parse, dec, conv, scale, capsf, p->sink, NULL) ? 1 : 0;
            } else {
                linked_ok = gst_element_link_many(depay, parse, dec, conv, capsf, p->sink, NULL) ? 1 : 0;
            }
        }
        gst_object_unref(depay_sink);
    }

    if (linked_ok) {
        gst_element_sync_state_with_parent(depay);
        gst_element_sync_state_with_parent(parse);
        gst_element_sync_state_with_parent(dec);
        gst_element_sync_state_with_parent(conv);
        if (scale) gst_element_sync_state_with_parent(scale);
        gst_element_sync_state_with_parent(capsf);
    } else {
        snprintf(p->last_error, sizeof(p->last_error), "failed to link %s pipeline", is_h265 ? "H265" : "H264");
        p->errored = 1;
    }
}

static GstPadProbeReturn on_pad_blocked(GstPad *pad, GstPadProbeInfo *info, gpointer user_data) {
    (void)info;
    CctvGstPlayer *p = (CctvGstPlayer *)user_data;
    GstCaps *caps = gst_pad_get_current_caps(pad);
    if (!caps) return GST_PAD_PROBE_OK;

    pthread_mutex_lock(&p->lock);
    if (p->closing || !p->pipeline) {
        pthread_mutex_unlock(&p->lock);
        gst_caps_unref(caps);
        return GST_PAD_PROBE_REMOVE;
    }

    GstStructure *st = gst_caps_get_structure(caps, 0);
    const char *media = gst_structure_get_string(st, "media");
    const char *encoding = gst_structure_get_string(st, "encoding-name");

    if (media && strcasecmp(media, "audio") == 0) {
        link_audio_pad(p, pad);
    } else if (media && strcasecmp(media, "video") == 0 && !p->linked) {
        p->linked = 1;
        link_video_pad(p, pad, encoding);
    }
    pthread_mutex_unlock(&p->lock);
    gst_caps_unref(caps);
    return GST_PAD_PROBE_REMOVE;
}

static void on_pad_added(GstElement *src, GstPad *pad, gpointer user_data) {
    (void)src;
    CctvGstPlayer *p = (CctvGstPlayer *)user_data;
    if (p->closing) return;
    gst_pad_add_probe(pad, GST_PAD_PROBE_TYPE_BLOCK_DOWNSTREAM, on_pad_blocked, p, NULL);
}

uint64_t cctv_gst_open_ex(
    const char *rtsp_url,
    uint32_t latency_ms,
    int32_t use_vaapi,
    int32_t protocols,
    int32_t drop_on_latency,
    uint64_t timeout_us,
    uint32_t target_w,
    uint32_t target_h,
    int32_t enable_audio
) {
    if (!rtsp_url || !rtsp_url[0]) return 0;
    cctv_gst_init();

    CctvGstPlayer *p = (CctvGstPlayer *)calloc(1, sizeof(CctvGstPlayer));
    if (!p) return 0;
    pthread_mutex_init(&p->lock, NULL);
    p->use_vaapi = use_vaapi ? 1 : 0;
    p->target_w = target_w;
    p->target_h = target_h;
    p->enable_audio = enable_audio ? 1 : 0;

    p->pipeline = gst_pipeline_new(NULL);
    p->src = gst_element_factory_make("rtspsrc", NULL);
    p->sink = gst_element_factory_make("appsink", NULL);
    if (!p->pipeline || !p->src || !p->sink) {
        if (p->pipeline) gst_object_unref(p->pipeline);
        if (p->src) gst_object_unref(p->src);
        if (p->sink) gst_object_unref(p->sink);
        pthread_mutex_destroy(&p->lock);
        free(p);
        return 0;
    }

    int proto_mask = protocols > 0 ? protocols : 4;
    guint64 t_us = timeout_us >= 1000000 ? (guint64)timeout_us : (guint64)10000000;
    g_object_set(
        p->src,
        "location", rtsp_url,
        "protocols", proto_mask,
        "latency", latency_ms > 0 ? latency_ms : 120,
        "drop-on-latency", drop_on_latency ? TRUE : FALSE,
        "timeout", t_us,
        "tcp-timeout", t_us,
        "do-rtsp-keep-alive", TRUE,
        NULL
    );

    g_object_set(
        p->sink,
        "sync", FALSE,
        "qos", FALSE,
        "max-buffers", 1,
        "drop", TRUE,
        NULL
    );

    GstAppSinkCallbacks cbs = {0};
    cbs.new_sample = on_new_sample;
    gst_app_sink_set_callbacks(GST_APP_SINK(p->sink), &cbs, p, NULL);

    gst_bin_add_many(GST_BIN(p->pipeline), p->src, p->sink, NULL);
    g_signal_connect(p->src, "pad-added", G_CALLBACK(on_pad_added), p);

    p->bus = gst_element_get_bus(p->pipeline);
    gst_element_set_state(p->pipeline, GST_STATE_PLAYING);
    return (uint64_t)(uintptr_t)p;
}

uint64_t cctv_gst_open(const char *rtsp_url, uint32_t latency_ms, int32_t use_vaapi) {
    return cctv_gst_open_ex(rtsp_url, latency_ms, use_vaapi, 4, 1, 10000000, 0, 0, 0);
}

uint64_t cctv_gst_frame_seq(uint64_t handle) {
    CctvGstPlayer *p = (CctvGstPlayer *)(uintptr_t)handle;
    if (!p) return 0;
    pthread_mutex_lock(&p->lock);
    uint64_t seq = p->frame_seq;
    pthread_mutex_unlock(&p->lock);
    return seq;
}

uint32_t cctv_gst_width(uint64_t handle) {
    CctvGstPlayer *p = (CctvGstPlayer *)(uintptr_t)handle;
    if (!p) return 0;
    pthread_mutex_lock(&p->lock);
    uint32_t w = p->width;
    pthread_mutex_unlock(&p->lock);
    return w;
}

uint32_t cctv_gst_height(uint64_t handle) {
    CctvGstPlayer *p = (CctvGstPlayer *)(uintptr_t)handle;
    if (!p) return 0;
    pthread_mutex_lock(&p->lock);
    uint32_t h = p->height;
    pthread_mutex_unlock(&p->lock);
    return h;
}

uint64_t cctv_gst_copy_rgba_zoom(
    uint64_t handle,
    uint8_t *out_buf,
    size_t out_len,
    uint32_t zoom_pct,
    int32_t pan_x_pct,
    int32_t pan_y_pct
) {
    CctvGstPlayer *p = (CctvGstPlayer *)(uintptr_t)handle;
    if (!p || !out_buf) return 0;
    pthread_mutex_lock(&p->lock);
    uint32_t w = p->width;
    uint32_t h = p->height;
    size_t needed = (size_t)w * (size_t)h * 4;
    uint64_t copied = 0;
    if (p->frame_rgba && needed > 0 && out_len >= needed) {
        if (zoom_pct <= 100) {
            memcpy(out_buf, p->frame_rgba, needed);
        } else {
            double z = (double)zoom_pct / 100.0;
            double crop_w = (double)w / z;
            double crop_h = (double)h / z;
            double max_x = (double)w - crop_w;
            double max_y = (double)h - crop_h;
            double px = ((double)pan_x_pct + 100.0) / 200.0;
            double py = ((double)pan_y_pct + 100.0) / 200.0;
            if (px < 0.0) px = 0.0;
            if (px > 1.0) px = 1.0;
            if (py < 0.0) py = 0.0;
            if (py > 1.0) py = 1.0;
            double x0 = max_x * px;
            double y0 = max_y * py;
            const uint32_t *src32 = (const uint32_t *)p->frame_rgba;
            uint32_t *dst32 = (uint32_t *)out_buf;
            for (uint32_t dy = 0; dy < h; dy++) {
                uint32_t sy = (uint32_t)(y0 + ((double)dy * crop_h) / (double)h);
                if (sy >= h) sy = h - 1;
                const uint32_t *srow = src32 + (size_t)sy * w;
                uint32_t *drow = dst32 + (size_t)dy * w;
                for (uint32_t dx = 0; dx < w; dx++) {
                    uint32_t sx = (uint32_t)(x0 + ((double)dx * crop_w) / (double)w);
                    if (sx >= w) sx = w - 1;
                    drow[dx] = srow[sx];
                }
            }
        }
        copied = (uint64_t)needed;
    }
    pthread_mutex_unlock(&p->lock);
    return copied;
}

uint64_t cctv_gst_copy_rgba(uint64_t handle, uint8_t *out_buf, size_t out_len) {
    return cctv_gst_copy_rgba_zoom(handle, out_buf, out_len, 100, 0, 0);
}

int32_t cctv_gst_save_png(uint64_t handle, const char *out_path) {
    CctvGstPlayer *p = (CctvGstPlayer *)(uintptr_t)handle;
    if (!p || !out_path || !out_path[0]) return 0;

    uint32_t w = 0, h = 0;
    uint8_t *copy = NULL;
    pthread_mutex_lock(&p->lock);
    if (p->frame_rgba && p->width > 0 && p->height > 0) {
        w = p->width;
        h = p->height;
        size_t sz = (size_t)w * (size_t)h * 4;
        copy = (uint8_t *)malloc(sz);
        if (copy) memcpy(copy, p->frame_rgba, sz);
    }
    pthread_mutex_unlock(&p->lock);
    if (!copy) return 0;

    FILE *fp = fopen(out_path, "wb");
    if (!fp) {
        free(copy);
        return 0;
    }
    png_structp png_ptr = png_create_write_struct(PNG_LIBPNG_VER_STRING, NULL, NULL, NULL);
    png_infop info_ptr = png_ptr ? png_create_info_struct(png_ptr) : NULL;
    if (!png_ptr || !info_ptr || setjmp(png_jmpbuf(png_ptr))) {
        if (png_ptr) png_destroy_write_struct(&png_ptr, info_ptr ? &info_ptr : NULL);
        fclose(fp);
        free(copy);
        return 0;
    }
    png_init_io(png_ptr, fp);
    png_set_IHDR(png_ptr, info_ptr, w, h, 8, PNG_COLOR_TYPE_RGBA,
                 PNG_INTERLACE_NONE, PNG_COMPRESSION_TYPE_DEFAULT, PNG_FILTER_TYPE_DEFAULT);
    png_write_info(png_ptr, info_ptr);
    png_bytep *rows = (png_bytep *)malloc(sizeof(png_bytep) * h);
    if (rows) {
        for (uint32_t y = 0; y < h; y++) {
            rows[y] = copy + (size_t)y * w * 4;
        }
        png_write_image(png_ptr, rows);
        png_write_end(png_ptr, NULL);
        free(rows);
    }
    png_destroy_write_struct(&png_ptr, &info_ptr);
    fclose(fp);
    free(copy);
    return 1;
}

int32_t cctv_gst_is_errored(uint64_t handle) {
    CctvGstPlayer *p = (CctvGstPlayer *)(uintptr_t)handle;
    if (!p) return 1;
    if (p->bus) {
        GstMessage *msg = NULL;
        while ((msg = gst_bus_pop(p->bus)) != NULL) {
            if (GST_MESSAGE_TYPE(msg) == GST_MESSAGE_ERROR) {
                GError *err = NULL;
                gchar *dbg = NULL;
                gst_message_parse_error(msg, &err, &dbg);
                if (err) {
                    snprintf(p->last_error, sizeof(p->last_error), "%s", err->message);
                    fprintf(stderr, "cctv-lite gst error: %s\n", err->message);
                    g_error_free(err);
                }
                if (dbg) g_free(dbg);
                p->errored = 1;
            } else if (GST_MESSAGE_TYPE(msg) == GST_MESSAGE_EOS) {
                p->errored = 1;
            }
            gst_message_unref(msg);
        }
    }
    return p->errored;
}

static void *teardown_worker(void *arg) {
    CctvGstPlayer *p = (CctvGstPlayer *)arg;
    if (p->pipeline) {
        gst_element_set_state(p->pipeline, GST_STATE_NULL);
        gst_object_unref(p->pipeline);
    }
    if (p->bus) {
        gst_object_unref(p->bus);
    }
    pthread_mutex_lock(&p->lock);
    free(p->frame_rgba);
    p->frame_rgba = NULL;
    pthread_mutex_unlock(&p->lock);
    pthread_mutex_destroy(&p->lock);
    free(p);
    return NULL;
}

void cctv_gst_close(uint64_t handle) {
    CctvGstPlayer *p = (CctvGstPlayer *)(uintptr_t)handle;
    if (!p) return;
    pthread_mutex_lock(&p->lock);
    p->closing = 1;
    pthread_mutex_unlock(&p->lock);
    pthread_t th;
    if (pthread_create(&th, NULL, teardown_worker, p) == 0) {
        pthread_detach(th);
    } else {
        teardown_worker(p);
    }
}

/* ── Zero-transcode lossless MP4 recorder ─────────────────────────────────── */

static GstPadProbeReturn on_rec_pad_blocked(GstPad *pad, GstPadProbeInfo *info, gpointer user_data) {
    (void)info;
    CctvGstRecorder *r = (CctvGstRecorder *)user_data;
    GstCaps *caps = gst_pad_get_current_caps(pad);
    if (!caps) return GST_PAD_PROBE_OK;

    pthread_mutex_lock(&r->lock);
    if (r->closing || r->linked || !r->pipeline) {
        pthread_mutex_unlock(&r->lock);
        gst_caps_unref(caps);
        return GST_PAD_PROBE_REMOVE;
    }
    GstStructure *st = gst_caps_get_structure(caps, 0);
    const char *media = gst_structure_get_string(st, "media");
    const char *encoding = gst_structure_get_string(st, "encoding-name");
    if (media && strcasecmp(media, "video") == 0) {
        r->linked = 1;
        int is_h265 = (encoding && (strcasecmp(encoding, "H265") == 0 || strcasecmp(encoding, "HEVC") == 0));
        GstElement *depay = gst_element_factory_make(is_h265 ? "rtph265depay" : "rtph264depay", NULL);
        GstElement *parse = gst_element_factory_make(is_h265 ? "h265parse" : "h264parse", NULL);
        if (depay && parse) {
            g_object_set(parse, "config-interval", -1, NULL);
            gst_bin_add_many(GST_BIN(r->pipeline), depay, parse, NULL);
            GstPad *ds = gst_element_get_static_pad(depay, "sink");
            if (ds && gst_pad_link(pad, ds) == GST_PAD_LINK_OK &&
                gst_element_link_many(depay, parse, r->mux, NULL)) {
                gst_element_sync_state_with_parent(depay);
                gst_element_sync_state_with_parent(parse);
            }
            if (ds) gst_object_unref(ds);
        }
    }
    pthread_mutex_unlock(&r->lock);
    gst_caps_unref(caps);
    return GST_PAD_PROBE_REMOVE;
}

static void on_rec_pad_added(GstElement *src, GstPad *pad, gpointer user_data) {
    (void)src;
    CctvGstRecorder *r = (CctvGstRecorder *)user_data;
    if (r->closing) return;
    gst_pad_add_probe(pad, GST_PAD_PROBE_TYPE_BLOCK_DOWNSTREAM, on_rec_pad_blocked, r, NULL);
}

uint64_t cctv_gst_rec_start(const char *rtsp_url, const char *mp4_path, int32_t protocols) {
    if (!rtsp_url || !mp4_path) return 0;
    cctv_gst_init();
    CctvGstRecorder *r = (CctvGstRecorder *)calloc(1, sizeof(CctvGstRecorder));
    if (!r) return 0;
    pthread_mutex_init(&r->lock, NULL);

    r->pipeline = gst_pipeline_new(NULL);
    r->src = gst_element_factory_make("rtspsrc", NULL);
    r->mux = gst_element_factory_make("mp4mux", NULL);
    r->sink = gst_element_factory_make("filesink", NULL);
    if (!r->pipeline || !r->src || !r->mux || !r->sink) {
        if (r->pipeline) gst_object_unref(r->pipeline);
        if (r->src) gst_object_unref(r->src);
        if (r->mux) gst_object_unref(r->mux);
        if (r->sink) gst_object_unref(r->sink);
        pthread_mutex_destroy(&r->lock);
        free(r);
        return 0;
    }

    g_object_set(r->src, "location", rtsp_url, "protocols", protocols > 0 ? protocols : 4, "latency", 200, NULL);
    g_object_set(r->mux, "fragment-duration", 1000, NULL);
    g_object_set(r->sink, "location", mp4_path, NULL);

    gst_bin_add_many(GST_BIN(r->pipeline), r->src, r->mux, r->sink, NULL);
    gst_element_link(r->mux, r->sink);
    g_signal_connect(r->src, "pad-added", G_CALLBACK(on_rec_pad_added), r);
    gst_element_set_state(r->pipeline, GST_STATE_PLAYING);
    return (uint64_t)(uintptr_t)r;
}

static void *rec_stop_worker(void *arg) {
    CctvGstRecorder *r = (CctvGstRecorder *)arg;
    if (r->pipeline) {
        /* Send EOS so mp4mux writes a valid moov trailer before closing */
        gst_element_send_event(r->pipeline, gst_event_new_eos());
        GstBus *bus = gst_element_get_bus(r->pipeline);
        if (bus) {
            GstMessage *msg = gst_bus_timed_pop_filtered(bus, 2 * GST_SECOND,
                (GstMessageType)(GST_MESSAGE_EOS | GST_MESSAGE_ERROR));
            if (msg) gst_message_unref(msg);
            gst_object_unref(bus);
        }
        gst_element_set_state(r->pipeline, GST_STATE_NULL);
        gst_object_unref(r->pipeline);
    }
    pthread_mutex_destroy(&r->lock);
    free(r);
    return NULL;
}

void cctv_gst_rec_stop(uint64_t rec_handle) {
    CctvGstRecorder *r = (CctvGstRecorder *)(uintptr_t)rec_handle;
    if (!r) return;
    pthread_mutex_lock(&r->lock);
    r->closing = 1;
    pthread_mutex_unlock(&r->lock);
    pthread_t th;
    if (pthread_create(&th, NULL, rec_stop_worker, r) == 0) {
        pthread_detach(th);
    } else {
        rec_stop_worker(r);
    }
}
