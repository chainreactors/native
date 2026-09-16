#include "record_ffi.h"

#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <libavcodec/avcodec.h>
#include <libavdevice/avdevice.h>
#include <libavformat/avformat.h>
#include <libavutil/error.h>
#include <libavutil/imgutils.h>
#include <libavutil/log.h>
#include <libavutil/opt.h>
#include <libswscale/swscale.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <xcb/xcb.h>
#endif

struct cyber_record_operation {
    atomic_int cancelled;
};

typedef struct cyber_input {
    AVFormatContext *format;
    AVCodecContext *decoder;
    AVPacket *packet;
    AVFrame *frame;
    int stream_index;
    AVRational stream_time_base;
} cyber_input;

typedef struct cyber_output {
    AVFormatContext *format;
    AVCodecContext *encoder;
    AVStream *stream;
    struct SwsContext *scaler;
    AVFrame *frame;
    AVPacket *packet;
    int header_written;
} cyber_output;

static void cyber_error(char *buffer, size_t size, const char *format, ...) {
    va_list args;
    if (buffer == NULL || size == 0) return;
    va_start(args, format);
    vsnprintf(buffer, size, format, args);
    va_end(args);
    buffer[size - 1] = '\0';
}

static void cyber_av_error(char *buffer, size_t size, const char *operation, int code) {
    char detail[AV_ERROR_MAX_STRING_SIZE] = {0};
    av_strerror(code, detail, sizeof(detail));
    cyber_error(buffer, size, "%s: %s", operation, detail);
}

static int cyber_interrupted(void *opaque) {
    cyber_record_operation *operation = (cyber_record_operation *)opaque;
    return operation != NULL && atomic_load_explicit(&operation->cancelled, memory_order_relaxed) != 0;
}

uint32_t cyber_record_abi_version(void) { return CYBER_RECORD_ABI_VERSION; }

cyber_record_operation *cyber_record_operation_new(void) {
    cyber_record_operation *operation = calloc(1, sizeof(*operation));
    if (operation != NULL) atomic_init(&operation->cancelled, 0);
    return operation;
}

void cyber_record_operation_cancel(cyber_record_operation *operation) {
    if (operation != NULL) atomic_store_explicit(&operation->cancelled, 1, memory_order_relaxed);
}

void cyber_record_operation_free(cyber_record_operation *operation) { free(operation); }

#ifdef _WIN32
typedef struct cyber_window_search {
    uint32_t pid;
    uint64_t best_area;
    HWND window;
} cyber_window_search;

static int cyber_windows_inspect(HWND window, cyber_record_target *target) {
    RECT rectangle;
    DWORD pid = 0;
    int length;
    wchar_t wide_title[CYBER_RECORD_TITLE_SIZE];
    if (!IsWindow(window) || !IsWindowVisible(window) || IsIconic(window)) return 0;
    if (!GetWindowRect(window, &rectangle)) return 0;
    if (rectangle.right <= rectangle.left || rectangle.bottom <= rectangle.top) return 0;
    memset(target, 0, sizeof(*target));
    target->kind = CYBER_RECORD_TARGET_WINDOW;
    target->window_handle = (uint64_t)(uintptr_t)window;
    GetWindowThreadProcessId(window, &pid);
    target->pid = (uint32_t)pid;
    target->width = rectangle.right - rectangle.left;
    target->height = rectangle.bottom - rectangle.top;
    length = GetWindowTextW(window, wide_title, CYBER_RECORD_TITLE_SIZE);
    if (length > 0) {
        WideCharToMultiByte(CP_UTF8, 0, wide_title, length, target->title,
                            CYBER_RECORD_TITLE_SIZE - 1, NULL, NULL);
    }
    snprintf(target->input_format, sizeof(target->input_format), "gdigrab");
    snprintf(target->input_url, sizeof(target->input_url), "hwnd=0x%llx",
             (unsigned long long)target->window_handle);
    return 1;
}

static BOOL CALLBACK cyber_windows_find(HWND window, LPARAM value) {
    cyber_window_search *search = (cyber_window_search *)(uintptr_t)value;
    cyber_record_target candidate;
    uint64_t area;
    if (!cyber_windows_inspect(window, &candidate) || candidate.pid != search->pid) return TRUE;
    area = (uint64_t)candidate.width * (uint64_t)candidate.height;
    if (area > search->best_area) {
        search->best_area = area;
        search->window = window;
    }
    return TRUE;
}

static int cyber_resolve_platform(const cyber_record_target_request *request,
                                  cyber_record_target *target,
                                  char *error_buffer, size_t error_buffer_size) {
    HWND window;
    if (request->kind == CYBER_RECORD_TARGET_DESKTOP) {
        memset(target, 0, sizeof(*target));
        target->kind = CYBER_RECORD_TARGET_DESKTOP;
        target->width = GetSystemMetrics(SM_CXVIRTUALSCREEN);
        target->height = GetSystemMetrics(SM_CYVIRTUALSCREEN);
        snprintf(target->input_format, sizeof(target->input_format), "gdigrab");
        snprintf(target->input_url, sizeof(target->input_url), "desktop");
        return 0;
    }
    if (request->window_handle != 0) {
        window = (HWND)(uintptr_t)request->window_handle;
    } else {
        cyber_window_search search = {request->pid, 0, NULL};
        if (!EnumWindows(cyber_windows_find, (LPARAM)(uintptr_t)&search)) {
            cyber_error(error_buffer, error_buffer_size, "enumerate windows for pid %u", request->pid);
            return -1;
        }
        window = search.window;
    }
    if (window == NULL || !cyber_windows_inspect(window, target)) {
        if (request->window_handle != 0)
            cyber_error(error_buffer, error_buffer_size,
                        "window 0x%llx is missing, hidden, or minimized",
                        (unsigned long long)request->window_handle);
        else
            cyber_error(error_buffer, error_buffer_size,
                        "no visible non-minimized window found for pid %u", request->pid);
        return -1;
    }
    return 0;
}
#else
typedef struct cyber_x11_window {
    uint32_t window;
    uint32_t pid;
    uint32_t width;
    uint32_t height;
    char title[CYBER_RECORD_TITLE_SIZE];
} cyber_x11_window;

static xcb_atom_t cyber_x11_atom(xcb_connection_t *connection, const char *name) {
    xcb_intern_atom_reply_t *reply = xcb_intern_atom_reply(
        connection, xcb_intern_atom(connection, 0, (uint16_t)strlen(name), name), NULL);
    xcb_atom_t atom = reply == NULL ? XCB_ATOM_NONE : reply->atom;
    free(reply);
    return atom;
}

static xcb_screen_t *cyber_x11_screen(xcb_connection_t *connection, int number) {
    xcb_screen_iterator_t iterator = xcb_setup_roots_iterator(xcb_get_setup(connection));
    while (number-- > 0 && iterator.rem) xcb_screen_next(&iterator);
    return iterator.rem ? iterator.data : NULL;
}

static int cyber_x11_inspect(xcb_connection_t *connection, xcb_window_t window,
                             xcb_atom_t pid_atom, xcb_atom_t name_atom,
                             cyber_x11_window *result) {
    xcb_get_window_attributes_reply_t *attributes = xcb_get_window_attributes_reply(
        connection, xcb_get_window_attributes(connection, window), NULL);
    xcb_get_geometry_reply_t *geometry;
    if (attributes == NULL || attributes->map_state != XCB_MAP_STATE_VIEWABLE) {
        free(attributes);
        return 0;
    }
    free(attributes);
    geometry = xcb_get_geometry_reply(connection, xcb_get_geometry(connection, window), NULL);
    if (geometry == NULL || geometry->width == 0 || geometry->height == 0) {
        free(geometry);
        return 0;
    }
    memset(result, 0, sizeof(*result));
    result->window = window;
    result->width = geometry->width;
    result->height = geometry->height;
    free(geometry);
    if (pid_atom != XCB_ATOM_NONE) {
        xcb_get_property_reply_t *property = xcb_get_property_reply(
            connection, xcb_get_property(connection, 0, window, pid_atom,
                                          XCB_ATOM_CARDINAL, 0, 1), NULL);
        if (property != NULL && xcb_get_property_value_length(property) >= 4)
            result->pid = *(uint32_t *)xcb_get_property_value(property);
        free(property);
    }
    if (name_atom != XCB_ATOM_NONE) {
        xcb_get_property_reply_t *property = xcb_get_property_reply(
            connection, xcb_get_property(connection, 0, window, name_atom,
                                          XCB_GET_PROPERTY_TYPE_ANY, 0,
                                          CYBER_RECORD_TITLE_SIZE - 1), NULL);
        if (property != NULL) {
            int length = xcb_get_property_value_length(property);
            if (length >= CYBER_RECORD_TITLE_SIZE) length = CYBER_RECORD_TITLE_SIZE - 1;
            if (length > 0) memcpy(result->title, xcb_get_property_value(property), (size_t)length);
            result->title[length] = '\0';
        }
        free(property);
    }
    return 1;
}

static int cyber_resolve_platform(const cyber_record_target_request *request,
                                  cyber_record_target *target,
                                  char *error_buffer, size_t error_buffer_size) {
    int screen_number = 0;
    xcb_connection_t *connection = xcb_connect(
        request->display != NULL && request->display[0] != '\0' ? request->display : NULL,
        &screen_number);
    xcb_screen_t *screen;
    xcb_atom_t pid_atom, name_atom;
    cyber_x11_window selected = {0};
    if (connection == NULL || xcb_connection_has_error(connection)) {
        if (connection != NULL) xcb_disconnect(connection);
        cyber_error(error_buffer, error_buffer_size, "connect to X11 display %s",
                    request->display == NULL ? "" : request->display);
        return -1;
    }
    screen = cyber_x11_screen(connection, screen_number);
    if (screen == NULL) {
        xcb_disconnect(connection);
        cyber_error(error_buffer, error_buffer_size, "resolve X11 screen");
        return -1;
    }
    if (request->kind == CYBER_RECORD_TARGET_DESKTOP) {
        memset(target, 0, sizeof(*target));
        target->kind = CYBER_RECORD_TARGET_DESKTOP;
        target->width = screen->width_in_pixels;
        target->height = screen->height_in_pixels;
        snprintf(target->input_format, sizeof(target->input_format), "x11grab");
        snprintf(target->input_url, sizeof(target->input_url), "%s", request->display);
        xcb_disconnect(connection);
        return 0;
    }
    pid_atom = cyber_x11_atom(connection, "_NET_WM_PID");
    name_atom = cyber_x11_atom(connection, "_NET_WM_NAME");
    if (request->window_handle != 0) {
        cyber_x11_inspect(connection, (xcb_window_t)request->window_handle,
                          pid_atom, name_atom, &selected);
    } else {
        xcb_atom_t list_atom = cyber_x11_atom(connection, "_NET_CLIENT_LIST");
        xcb_get_property_reply_t *list = xcb_get_property_reply(
            connection, xcb_get_property(connection, 0, screen->root, list_atom,
                                          XCB_ATOM_WINDOW, 0, UINT32_MAX), NULL);
        uint64_t best_area = 0;
        if (list != NULL) {
            int count = xcb_get_property_value_length(list) / (int)sizeof(xcb_window_t);
            xcb_window_t *windows = xcb_get_property_value(list);
            int index;
            for (index = 0; index < count; index++) {
                cyber_x11_window candidate;
                uint64_t area;
                if (!cyber_x11_inspect(connection, windows[index], pid_atom, name_atom, &candidate) ||
                    candidate.pid != request->pid) continue;
                area = (uint64_t)candidate.width * candidate.height;
                if (area > best_area) {
                    best_area = area;
                    selected = candidate;
                }
            }
        }
        free(list);
    }
    xcb_disconnect(connection);
    if (selected.window == 0) {
        if (request->window_handle != 0)
            cyber_error(error_buffer, error_buffer_size,
                        "X11 window 0x%llx is missing, hidden, or minimized",
                        (unsigned long long)request->window_handle);
        else
            cyber_error(error_buffer, error_buffer_size,
                        "no visible X11 window found for pid %u", request->pid);
        return -1;
    }
    memset(target, 0, sizeof(*target));
    target->kind = CYBER_RECORD_TARGET_WINDOW;
    target->window_handle = selected.window;
    target->pid = selected.pid;
    target->width = selected.width;
    target->height = selected.height;
    snprintf(target->title, sizeof(target->title), "%s", selected.title);
    snprintf(target->input_format, sizeof(target->input_format), "x11grab");
    snprintf(target->input_url, sizeof(target->input_url), "%s", request->display);
    snprintf(target->option_key, sizeof(target->option_key), "window_id");
    snprintf(target->option_value, sizeof(target->option_value), "%u", selected.window);
    return 0;
}
#endif

int cyber_record_resolve_target(const cyber_record_target_request *request,
                                cyber_record_target *target,
                                char *error_buffer, size_t error_buffer_size) {
    if (request == NULL || target == NULL ||
        (request->kind != CYBER_RECORD_TARGET_DESKTOP && request->kind != CYBER_RECORD_TARGET_WINDOW)) {
        cyber_error(error_buffer, error_buffer_size, "invalid capture target request");
        return -1;
    }
    return cyber_resolve_platform(request, target, error_buffer, error_buffer_size);
}

static void cyber_input_close(cyber_input *input) {
    if (input == NULL) return;
    av_frame_free(&input->frame);
    av_packet_free(&input->packet);
    avcodec_free_context(&input->decoder);
    if (input->format != NULL) avformat_close_input(&input->format);
}

static int cyber_input_open(cyber_input *input, cyber_record_operation *operation,
                            const cyber_record_target *target, int fps,
                            char *error_buffer, size_t error_buffer_size) {
    const AVInputFormat *input_format;
    const AVCodec *decoder;
    AVDictionary *options = NULL;
    int result, index;
    char rate[16];
    memset(input, 0, sizeof(*input));
    av_log_set_level(AV_LOG_WARNING);
    avdevice_register_all();
    input_format = av_find_input_format(target->input_format);
    if (input_format == NULL) {
        cyber_error(error_buffer, error_buffer_size, "FFmpeg input device %s is unavailable", target->input_format);
        return -1;
    }
    input->format = avformat_alloc_context();
    if (input->format == NULL) {
        cyber_error(error_buffer, error_buffer_size, "allocate input context");
        return -1;
    }
    input->format->interrupt_callback.callback = cyber_interrupted;
    input->format->interrupt_callback.opaque = operation;
    snprintf(rate, sizeof(rate), "%d", fps);
    av_dict_set(&options, "framerate", rate, 0);
    av_dict_set(&options, "draw_mouse", "1", 0);
    if (target->option_key[0] != '\0') av_dict_set(&options, target->option_key, target->option_value, 0);
    result = avformat_open_input(&input->format, target->input_url, input_format, &options);
    av_dict_free(&options);
    if (result < 0) {
        cyber_av_error(error_buffer, error_buffer_size, "open capture input", result);
        cyber_input_close(input);
        return -1;
    }
    result = avformat_find_stream_info(input->format, NULL);
    if (result < 0) {
        cyber_av_error(error_buffer, error_buffer_size, "read capture stream", result);
        cyber_input_close(input);
        return -1;
    }
    input->stream_index = -1;
    for (index = 0; index < (int)input->format->nb_streams; index++) {
        if (input->format->streams[index]->codecpar->codec_type == AVMEDIA_TYPE_VIDEO) {
            input->stream_index = index;
            break;
        }
    }
    if (input->stream_index < 0) {
        cyber_error(error_buffer, error_buffer_size, "capture input has no video stream");
        cyber_input_close(input);
        return -1;
    }
    decoder = avcodec_find_decoder(input->format->streams[input->stream_index]->codecpar->codec_id);
    input->decoder = decoder == NULL ? NULL : avcodec_alloc_context3(decoder);
    if (input->decoder == NULL) {
        cyber_error(error_buffer, error_buffer_size, "allocate capture decoder");
        cyber_input_close(input);
        return -1;
    }
    result = avcodec_parameters_to_context(input->decoder,
                                            input->format->streams[input->stream_index]->codecpar);
    if (result >= 0) result = avcodec_open2(input->decoder, decoder, NULL);
    if (result < 0) {
        cyber_av_error(error_buffer, error_buffer_size, "open capture decoder", result);
        cyber_input_close(input);
        return -1;
    }
    input->stream_time_base = input->format->streams[input->stream_index]->time_base;
    input->packet = av_packet_alloc();
    input->frame = av_frame_alloc();
    if (input->packet == NULL || input->frame == NULL) {
        cyber_error(error_buffer, error_buffer_size, "allocate capture packet/frame");
        cyber_input_close(input);
        return -1;
    }
    return 0;
}

static int cyber_input_next(cyber_input *input, cyber_record_operation *operation,
                            char *error_buffer, size_t error_buffer_size) {
    int result;
    for (;;) {
        if (cyber_interrupted(operation)) return AVERROR_EXIT;
        result = av_read_frame(input->format, input->packet);
        if (result < 0) return result;
        if (input->packet->stream_index != input->stream_index) {
            av_packet_unref(input->packet);
            continue;
        }
        result = avcodec_send_packet(input->decoder, input->packet);
        av_packet_unref(input->packet);
        if (result < 0) {
            cyber_av_error(error_buffer, error_buffer_size, "send capture packet", result);
            return result;
        }
        result = avcodec_receive_frame(input->decoder, input->frame);
        if (result == AVERROR(EAGAIN)) continue;
        if (result < 0) {
            cyber_av_error(error_buffer, error_buffer_size, "receive capture frame", result);
            return result;
        }
        return 0;
    }
}

int cyber_record_screenshot(cyber_record_operation *operation,
                            const cyber_record_target *target, int32_t fps,
                            cyber_record_frame *frame,
                            char *error_buffer, size_t error_buffer_size) {
    cyber_input input;
    struct SwsContext *scaler = NULL;
    uint8_t *destination[4] = {0};
    int linesize[4] = {0};
    int result;
    if (operation == NULL || target == NULL || frame == NULL || fps <= 0) {
        cyber_error(error_buffer, error_buffer_size, "invalid screenshot request");
        return -1;
    }
    memset(frame, 0, sizeof(*frame));
    if (cyber_input_open(&input, operation, target, fps, error_buffer, error_buffer_size) != 0) return -1;
    result = cyber_input_next(&input, operation, error_buffer, error_buffer_size);
    if (result < 0) {
        if (result == AVERROR_EXIT && cyber_interrupted(operation))
            cyber_error(error_buffer, error_buffer_size, "capture cancelled");
        else if (error_buffer != NULL && error_buffer[0] == '\0')
            cyber_av_error(error_buffer, error_buffer_size, "read screenshot frame", result);
        cyber_input_close(&input);
        return -1;
    }
    scaler = sws_getContext(input.frame->width, input.frame->height,
                            (enum AVPixelFormat)input.frame->format,
                            input.frame->width, input.frame->height, AV_PIX_FMT_RGBA,
                            SWS_BILINEAR, NULL, NULL, NULL);
    if (scaler == NULL || av_image_alloc(destination, linesize, input.frame->width,
                                         input.frame->height, AV_PIX_FMT_RGBA, 1) < 0) {
        cyber_error(error_buffer, error_buffer_size, "allocate screenshot pixels");
        sws_freeContext(scaler);
        cyber_input_close(&input);
        return -1;
    }
    result = sws_scale(scaler, (const uint8_t *const *)input.frame->data,
                       input.frame->linesize, 0, input.frame->height,
                       destination, linesize);
    if (result <= 0) {
        cyber_error(error_buffer, error_buffer_size, "convert screenshot pixels");
        av_freep(&destination[0]);
        sws_freeContext(scaler);
        cyber_input_close(&input);
        return -1;
    }
    frame->data = destination[0];
    frame->width = input.frame->width;
    frame->height = input.frame->height;
    frame->stride = linesize[0];
    frame->size = (size_t)linesize[0] * input.frame->height;
    sws_freeContext(scaler);
    cyber_input_close(&input);
    return 0;
}

void cyber_record_frame_free(cyber_record_frame *frame) {
    if (frame == NULL) return;
    av_freep(&frame->data);
    memset(frame, 0, sizeof(*frame));
}

static int cyber_output_close(cyber_output *output, int write_trailer,
                              char *error_buffer, size_t error_buffer_size) {
    int result = 0, close_result;
    if (output == NULL) return 0;
    if (write_trailer && output->header_written && output->format != NULL) {
        result = av_write_trailer(output->format);
        if (result < 0)
            cyber_av_error(error_buffer, error_buffer_size, "write MP4 trailer", result);
    }
    av_packet_free(&output->packet);
    av_frame_free(&output->frame);
    sws_freeContext(output->scaler);
    avcodec_free_context(&output->encoder);
    if (output->format != NULL) {
        if (output->format->pb != NULL) {
            close_result = avio_closep(&output->format->pb);
            if (result >= 0 && close_result < 0) {
                result = close_result;
                cyber_av_error(error_buffer, error_buffer_size, "close MP4 output", close_result);
            }
        }
        avformat_free_context(output->format);
    }
    return result < 0 ? -1 : 0;
}

static int cyber_output_open(cyber_output *output, const char *path, int fps,
                             const AVFrame *source,
                             char *error_buffer, size_t error_buffer_size) {
    const AVCodec *codec;
    AVDictionary *options = NULL;
    int result, width = source->width & ~1, height = source->height & ~1;
    memset(output, 0, sizeof(*output));
    if (width <= 0 || height <= 0) {
        cyber_error(error_buffer, error_buffer_size, "invalid capture dimensions %dx%d",
                    source->width, source->height);
        return -1;
    }
    result = avformat_alloc_output_context2(&output->format, NULL, "mp4", path);
    codec = avcodec_find_encoder_by_name("libx264");
    if (result < 0 || output->format == NULL || codec == NULL) {
        cyber_error(error_buffer, error_buffer_size, "allocate MP4/libx264 output");
        cyber_output_close(output, 0, NULL, 0);
        return -1;
    }
    output->encoder = avcodec_alloc_context3(codec);
    if (output->encoder == NULL) {
        cyber_error(error_buffer, error_buffer_size, "allocate libx264 context");
        cyber_output_close(output, 0, NULL, 0);
        return -1;
    }
    output->encoder->width = width;
    output->encoder->height = height;
    output->encoder->pix_fmt = AV_PIX_FMT_YUV420P;
    output->encoder->time_base = (AVRational){1, fps};
    output->encoder->framerate = (AVRational){fps, 1};
    output->encoder->gop_size = fps * 2;
    output->encoder->max_b_frames = 2;
    if (output->format->oformat->flags & AVFMT_GLOBALHEADER)
        output->encoder->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
    av_dict_set(&options, "preset", "veryfast", 0);
    av_dict_set(&options, "crf", "23", 0);
    result = avcodec_open2(output->encoder, codec, &options);
    av_dict_free(&options);
    if (result < 0) {
        cyber_av_error(error_buffer, error_buffer_size, "open libx264 encoder", result);
        cyber_output_close(output, 0, NULL, 0);
        return -1;
    }
    output->stream = avformat_new_stream(output->format, NULL);
    if (output->stream == NULL ||
        avcodec_parameters_from_context(output->stream->codecpar, output->encoder) < 0) {
        cyber_error(error_buffer, error_buffer_size, "create MP4 stream");
        cyber_output_close(output, 0, NULL, 0);
        return -1;
    }
    output->stream->time_base = output->encoder->time_base;
    result = avio_open(&output->format->pb, path, AVIO_FLAG_WRITE);
    if (result < 0) {
        cyber_av_error(error_buffer, error_buffer_size, "open MP4 output", result);
        cyber_output_close(output, 0, NULL, 0);
        return -1;
    }
    av_dict_set(&options, "movflags", "+faststart", 0);
    result = avformat_write_header(output->format, &options);
    av_dict_free(&options);
    if (result < 0) {
        cyber_av_error(error_buffer, error_buffer_size, "write MP4 header", result);
        cyber_output_close(output, 0, NULL, 0);
        return -1;
    }
    output->header_written = 1;
    output->scaler = sws_getContext(source->width, source->height,
                                    (enum AVPixelFormat)source->format,
                                    width, height, AV_PIX_FMT_YUV420P,
                                    SWS_BILINEAR, NULL, NULL, NULL);
    output->frame = av_frame_alloc();
    output->packet = av_packet_alloc();
    if (output->scaler == NULL || output->frame == NULL || output->packet == NULL) {
        cyber_error(error_buffer, error_buffer_size, "allocate encoder conversion state");
        cyber_output_close(output, 1, NULL, 0);
        return -1;
    }
    output->frame->width = width;
    output->frame->height = height;
    output->frame->format = AV_PIX_FMT_YUV420P;
    result = av_frame_get_buffer(output->frame, 32);
    if (result < 0) {
        cyber_av_error(error_buffer, error_buffer_size, "allocate encoder frame", result);
        cyber_output_close(output, 1, NULL, 0);
        return -1;
    }
    return 0;
}

static int cyber_output_drain(cyber_output *output,
                              char *error_buffer, size_t error_buffer_size) {
    int result;
    for (;;) {
        result = avcodec_receive_packet(output->encoder, output->packet);
        if (result == AVERROR(EAGAIN) || result == AVERROR_EOF) return 0;
        if (result < 0) {
            cyber_av_error(error_buffer, error_buffer_size, "receive encoded packet", result);
            return -1;
        }
        output->packet->stream_index = output->stream->index;
        av_packet_rescale_ts(output->packet, output->encoder->time_base, output->stream->time_base);
        result = av_interleaved_write_frame(output->format, output->packet);
        av_packet_unref(output->packet);
        if (result < 0) {
            cyber_av_error(error_buffer, error_buffer_size, "write encoded packet", result);
            return -1;
        }
    }
}

static int cyber_output_frame(cyber_output *output, const AVFrame *source, int64_t pts,
                              char *error_buffer, size_t error_buffer_size) {
    int result = av_frame_make_writable(output->frame);
    if (result < 0) {
        cyber_av_error(error_buffer, error_buffer_size, "make encoder frame writable", result);
        return -1;
    }
    result = sws_scale(output->scaler, (const uint8_t *const *)source->data,
                       source->linesize, 0, source->height,
                       output->frame->data, output->frame->linesize);
    if (result <= 0) {
        cyber_error(error_buffer, error_buffer_size, "convert video frame");
        return -1;
    }
    output->frame->pts = pts;
    output->frame->pict_type = AV_PICTURE_TYPE_NONE;
    result = avcodec_send_frame(output->encoder, output->frame);
    if (result < 0) {
        cyber_av_error(error_buffer, error_buffer_size, "send encoder frame", result);
        return -1;
    }
    return cyber_output_drain(output, error_buffer, error_buffer_size);
}

int cyber_record_write_mp4(cyber_record_operation *operation,
                           const cyber_record_target *target, const char *output_path,
                           int32_t fps, cyber_record_media *media,
                           char *error_buffer, size_t error_buffer_size) {
    cyber_input input;
    cyber_output output;
    int result = 0, opened = 0;
    if (operation == NULL || target == NULL || output_path == NULL || media == NULL || fps <= 0) {
        cyber_error(error_buffer, error_buffer_size, "invalid recording request");
        return -1;
    }
    memset(media, 0, sizeof(*media));
    memset(&output, 0, sizeof(output));
    if (cyber_input_open(&input, operation, target, fps, error_buffer, error_buffer_size) != 0) return -1;
    for (;;) {
        result = cyber_input_next(&input, operation, error_buffer, error_buffer_size);
        if (result < 0) {
            if (cyber_interrupted(operation)) result = 0;
            else if (result == AVERROR_EOF)
                cyber_error(error_buffer, error_buffer_size, "capture target closed or became unavailable");
            else if (error_buffer != NULL && error_buffer[0] == '\0')
                cyber_av_error(error_buffer, error_buffer_size, "read capture frame", result);
            break;
        }
        if (!opened) {
            if (cyber_output_open(&output, output_path, fps, input.frame,
                                  error_buffer, error_buffer_size) != 0) {
                result = -1;
                break;
            }
            opened = 1;
            media->width = output.encoder->width;
            media->height = output.encoder->height;
        }
        if (input.frame->width < media->width || input.frame->height < media->height) {
            cyber_error(error_buffer, error_buffer_size, "capture target shrank from %dx%d to %dx%d",
                        media->width, media->height, input.frame->width, input.frame->height);
            result = -1;
            break;
        }
        if (cyber_output_frame(&output, input.frame, media->frames,
                               error_buffer, error_buffer_size) != 0) {
            result = -1;
            break;
        }
        media->frames++;
        av_frame_unref(input.frame);
    }
    if (opened) {
        if (result == 0 && media->frames > 0) {
            int flush_result = avcodec_send_frame(output.encoder, NULL);
            if (flush_result < 0)
                cyber_av_error(error_buffer, error_buffer_size, "flush video encoder", flush_result);
            else
                flush_result = cyber_output_drain(&output, error_buffer, error_buffer_size);
            if (flush_result < 0) result = -1;
        }
        if (cyber_output_close(&output, 1,
                               result == 0 ? error_buffer : NULL,
                               result == 0 ? error_buffer_size : 0) != 0 && result == 0)
            result = -1;
    }
    cyber_input_close(&input);
    if (media->frames == 0 && result == 0) {
        cyber_error(error_buffer, error_buffer_size, "recording stopped before producing frames");
        return -1;
    }
    return result < 0 ? -1 : 0;
}
