/* Copyright (C) 2026 BrowserPS5 contributors

This program is free software; you can redistribute it and/or modify it
under the terms of the GNU General Public License as published by the
Free Software Foundation; either version 3, or (at your option) any
later version.

This program is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
GNU General Public License for more details.

You should have received a copy of the GNU General Public License
along with this program; see the file COPYING. If not, see
<http://www.gnu.org/licenses/>.  */

// ps5audiosrc on the PC: listed, made and read the way WebKit does it
// (GStreamerCaptureDeviceManager, GStreamerCapturer), over a sceAudioIn whose
// samples count up. Fails on a gap, a repeat or a port left open.

#include <gst/gst.h>
#include <stdint.h>

gboolean browserps5_audio_src_register(void);

static int inits, opens, closes;
static unsigned open_now;  // a bit per port that is open
static uint16_t next_sample;
static gboolean crashed;  // the ports are being closed under the sources
static void (*crash_hook)(void);

void browserps5_crash_hook(void (*hook)(void)) {
  crash_hook = hook;
}

int32_t sceAudioInInit(void) {
  return inits++ ? (int32_t)0x8026000e : 0;  // as the console: done already
}

int32_t sceUserServiceGetInitialUser(int32_t* user) {
  *user = 1;
  return 0;
}

int32_t sceAudioInOpen(int32_t user, int32_t type, int32_t index,
                       uint32_t frames, uint32_t rate, uint32_t param) {
  g_assert_true(user == 1 && type == 1 && index == 0 && frames == 256 &&
                rate == 48000 && param == 0);
  open_now |= 1u << opens;
  return opens++;
}

int32_t sceAudioInInput(int32_t handle, void* samples) {
  uint16_t* s = samples;
  if(crashed) {
    return -1;
  }
  g_assert_true(open_now & 1u << handle);
  g_usleep(G_USEC_PER_SEC * 256 / 48000);  // one block at a time, as the port
  for(int i = 0; i < 256; i++) {
    s[i] = next_sample++;
  }
  return 256;
}

int32_t sceAudioInClose(int32_t handle) {
  g_assert_true(open_now & 1u << handle);
  open_now &= ~(1u << handle);
  closes++;
  return 0;
}

static uint16_t expected;
static int samples_seen, gaps;

static void
on_buffer(GstElement* sink, GstBuffer* buffer, GstPad* pad, gpointer data) {
  GstMapInfo map;
  (void)sink, (void)pad, (void)data;
  g_assert_true(gst_buffer_map(buffer, &map, GST_MAP_READ));
  const uint16_t* s = (const uint16_t*)map.data;
  for(gsize i = 0; i < map.size / 2; i++) {
    gaps += samples_seen && s[i] != expected;
    expected = s[i] + 1;
    samples_seen++;
  }
  gst_buffer_unmap(buffer, &map);
}

static GstDevice*
find_microphone(void) {
  GstDeviceMonitor* monitor = gst_device_monitor_new();
  GstCaps* caps = gst_caps_new_empty_simple("audio/x-raw");
  GstDevice* mic = NULL;

  gst_device_monitor_add_filter(monitor, "Audio/Source", caps);  // WebKit's
  gst_caps_unref(caps);
  g_assert_true(gst_device_monitor_start(monitor));
  GList* devices = gst_device_monitor_get_devices(monitor);
  for(GList* l = devices; l; l = l->next) {
    GstStructure* p = gst_device_get_properties(l->data);
    if(p && !g_strcmp0(gst_structure_get_string(p, "persistent-id"),
                       "browserps5-microphone")) {
      g_assert_null(mic);
      mic = gst_object_ref(l->data);
    }
    g_clear_pointer(&p, gst_structure_free);
  }
  g_list_free_full(devices, gst_object_unref);
  gst_device_monitor_stop(monitor);
  gst_object_unref(monitor);
  g_assert_nonnull(mic);
  return mic;
}

// Two recordings at once (a page that asks twice): each closes its own port,
// whichever stops first.
static void
overlap(GstDevice* mic, int first) {
  GstElement* pipeline[2];

  for(int i = 0; i < 2; i++) {
    pipeline[i] = gst_pipeline_new(NULL);
    GstElement* source = gst_device_create_element(mic, NULL);
    GstElement* sink = gst_element_factory_make("fakesink", NULL);
    gst_bin_add_many(GST_BIN(pipeline[i]), source, sink, NULL);
    g_assert_true(gst_element_link(source, sink));
    g_assert_cmpint(gst_element_set_state(pipeline[i], GST_STATE_PLAYING), !=,
                    GST_STATE_CHANGE_FAILURE);
    g_assert_cmpint(gst_element_get_state(pipeline[i], NULL, NULL,
                                          5 * GST_SECOND), ==,
                    GST_STATE_CHANGE_SUCCESS);
  }
  g_usleep(G_USEC_PER_SEC / 10);
  gst_element_set_state(pipeline[first], GST_STATE_NULL);
  g_usleep(G_USEC_PER_SEC / 10);
  gst_element_set_state(pipeline[!first], GST_STATE_NULL);
  gst_object_unref(pipeline[0]);
  gst_object_unref(pipeline[1]);
}

// A crashing WebProcess: the hook closes every port that is still open.
static void
crash(GstDevice* mic) {
  for(int i = 0; i < 2; i++) {
    GstElement* pipeline = gst_pipeline_new(NULL);
    GstElement* source = gst_device_create_element(mic, NULL);
    GstElement* sink = gst_element_factory_make("fakesink", NULL);
    gst_bin_add_many(GST_BIN(pipeline), source, sink, NULL);
    g_assert_true(gst_element_link(source, sink));
    gst_element_set_state(pipeline, GST_STATE_PLAYING);
    g_assert_cmpint(gst_element_get_state(pipeline, NULL, NULL,
                                          5 * GST_SECOND), ==,
                    GST_STATE_CHANGE_SUCCESS);
  }
  g_assert_nonnull(crash_hook);
  g_assert_cmpuint(open_now, !=, 0);
  crashed = TRUE;
  crash_hook();
  g_assert_cmpuint(open_now, ==, 0);  // and the process ends here, as a crashed one
}

static void
record(GstDevice* mic) {
  GstElement* pipeline = gst_pipeline_new(NULL);
  GstElement* source = gst_device_create_element(mic, "mic");
  GstElement* sink = gst_element_factory_make("fakesink", NULL);

  g_assert_nonnull(source);
  g_object_set(source, "do-timestamp", TRUE, "num-buffers", 200, NULL);
  g_object_set(sink, "signal-handoffs", TRUE, NULL);
  g_signal_connect(sink, "handoff", G_CALLBACK(on_buffer), NULL);
  gst_bin_add_many(GST_BIN(pipeline), source, sink, NULL);
  g_assert_true(gst_element_link(source, sink));
  samples_seen = 0;
  g_assert_cmpint(gst_element_set_state(pipeline, GST_STATE_PLAYING), !=,
                  GST_STATE_CHANGE_FAILURE);
  GstBus* bus = gst_element_get_bus(pipeline);
  GstMessage* m = gst_bus_timed_pop_filtered(
      bus, 10 * GST_SECOND, GST_MESSAGE_EOS | GST_MESSAGE_ERROR);
  g_assert_nonnull(m);
  g_assert_cmpint(GST_MESSAGE_TYPE(m), ==, GST_MESSAGE_EOS);
  gst_message_unref(m);
  gst_object_unref(bus);
  gst_element_set_state(pipeline, GST_STATE_NULL);
  gst_object_unref(pipeline);
}

int
main(int argc, char** argv) {
  gst_init(&argc, &argv);
  g_assert_true(browserps5_audio_src_register());
  GstDevice* mic = find_microphone();
  gchar* name = gst_device_get_display_name(mic);
  gchar* klass = gst_device_get_device_class(mic);
  g_assert_cmpstr(name, ==, "Microphone");
  g_assert_cmpstr(klass, ==, "Audio/Source");
  g_free(name);
  g_free(klass);

  for(int run = 1; run <= 2; run++) {  // a second song opens the port again
    record(mic);
    g_print("run %d: %d samples, %d gaps, %d opens, %d closes\n", run,
            samples_seen, gaps, opens, closes);
    g_assert_cmpint(samples_seen, >=, 48000);
    g_assert_cmpint(gaps, ==, 0);
    g_assert_cmpint(opens, ==, run);
    g_assert_cmpint(closes, ==, run);
  }
  for(int first = 0; first < 2; first++) {
    overlap(mic, first);
    g_print("two at once, stopping %d first: %d opens, %d closes\n", first,
            opens, closes);
    g_assert_cmpint(opens, ==, 4 + 2 * first);
    g_assert_cmpint(closes, ==, opens);
    g_assert_cmpuint(open_now, ==, 0);
  }
  crash(mic);
  g_print("crash with two open: all closed\n");
  g_print("PASS\n");
  return 0;
}
