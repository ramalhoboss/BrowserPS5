/* Copyright (C) 2026 BrowserPS5 contributors
 *
 * This program is free software; you can redistribute it and/or modify it
 * under the terms of the GNU General Public License as published by the
 * Free Software Foundation; either version 3, or (at your option) any
 * later version.
 *
 * ps5audiosink.c on a PC (Linux, a host GStreamer; sink_host_test.sh): this
 * program stands in for the browser's title (makes the shared-memory rings and
 * drains them at 48 kHz, as title.cpp's sound_thread does), runs a pipeline
 * into the sink and says how much of the sound arrived; under 90% fails.
 *
 *   sink_host_test live   as Web Audio: a live appsrc of 128 frames at
 *                         44.1 kHz stamped by sample count, then a clocksync,
 *                         as WebKit's AudioDestinationGStreamer
 *   sink_host_test file   as an <audio> element: all the data at once
 */
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include <gst/gst.h>
#include <gst/app/gstappsrc.h>

#include "audio_ring.h"
#include "ps5audiosink.h"

#define RATE    44100
#define QUANTUM 128
#define SECONDS 2

/* The sink's PS5 calls: never made while the rings are there. */
int32_t sceAudioOutInit(void) { return 0; }
int32_t sceAudioOutOpen(int32_t u, int32_t t, int32_t i, uint32_t f, uint32_t r, uint32_t fmt) { return -1; }
int32_t sceAudioOutOutput(int32_t h, const void* s) { return -1; }
int32_t sceAudioOutClose(int32_t h) { return 0; }
gboolean browserps5_video_sink_register(void) { return TRUE; }

static audio_ring_t* ring;
static volatile int quit;
static uint64_t heard; /* non-silent frames taken from the rings */

static void* title(void* arg) {
  struct timespec next;
  clock_gettime(CLOCK_MONOTONIC, &next);
  while(!quit) {
    for(int s = 0; s < AUDIO_RING_SLOTS; s++) {
      audio_slot_t* slot = &ring->slots[s];
      if(__atomic_load_n(&slot->state, __ATOMIC_ACQUIRE) != AUDIO_SLOT_PLAYING) continue;
      uint64_t written = __atomic_load_n(&slot->written, __ATOMIC_ACQUIRE);
      uint64_t flush_to = __atomic_load_n(&slot->flush_to, __ATOMIC_ACQUIRE);
      uint64_t read = slot->read;
      if(flush_to > read && flush_to <= written) read = flush_to;
      uint64_t n = written - read < AUDIO_RING_BLOCK ? written - read : AUDIO_RING_BLOCK;
      for(uint64_t i = 0; i < n; i++) {
        unsigned at = (read + i) % AUDIO_RING_FRAMES;
        if(slot->samples[2 * at] || slot->samples[2 * at + 1]) heard++;
      }
      __atomic_store_n(&slot->read, read + n, __ATOMIC_RELEASE);
    }
    __atomic_store_n(&ring->consumer_ns, audio_ring_now_ns(), __ATOMIC_RELEASE);
    next.tv_nsec += 1000000000ll * AUDIO_RING_BLOCK / AUDIO_RING_RATE;
    if(next.tv_nsec >= 1000000000) next.tv_nsec -= 1000000000, next.tv_sec++;
    clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &next, NULL);
  }
  return NULL;
}

/* A square wave: no sample of it is zero. */
static GstBuffer* tone(guint64 first, guint frames) {
  GstBuffer* buffer = gst_buffer_new_allocate(NULL, frames * 4, NULL);
  GstMapInfo map;
  gst_buffer_map(buffer, &map, GST_MAP_WRITE);
  int16_t* s = (int16_t*)map.data;
  for(guint i = 0; i < frames; i++)
    s[2 * i] = s[2 * i + 1] = ((first + i) / 50) % 2 ? 8000 : -8000;
  gst_buffer_unmap(buffer, &map);
  GST_BUFFER_PTS(buffer) = gst_util_uint64_scale(first, GST_SECOND, RATE);
  GST_BUFFER_DURATION(buffer) = gst_util_uint64_scale(frames, GST_SECOND, RATE);
  return buffer;
}

int main(int argc, char** argv) {
  gst_init(&argc, &argv);
  const int live = argc < 2 || strcmp(argv[1], "file");

  shm_unlink(AUDIO_RING_SHM);
  int fd = shm_open(AUDIO_RING_SHM, O_RDWR | O_CREAT | O_EXCL, 0600);
  if(fd < 0 || ftruncate(fd, sizeof(audio_ring_t))) return perror("shm"), 2;
  ring = mmap(NULL, sizeof(audio_ring_t), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  ring->version = AUDIO_RING_VERSION;
  ring->magic = AUDIO_RING_MAGIC;
  ring->consumer_ns = audio_ring_now_ns();
  pthread_t reader;
  pthread_create(&reader, NULL, title, NULL);

  browserps5_audio_sink_register();
  /* WebKit's Web Audio pipeline (AudioDestinationGStreamer::initializePipeline):
   * the clocksync releases each buffer only when its time comes. */
  GstElement* pipeline = gst_parse_launch(
      live ? "appsrc name=src format=time block=true ! clocksync ! audioconvert ! audioresample ! queue ! ps5audiosink"
           : "appsrc name=src format=time block=true ! audioconvert ! audioresample ! queue ! ps5audiosink",
      NULL);
  GstElement* src = gst_bin_get_by_name(GST_BIN(pipeline), "src");
  GstCaps* caps = gst_caps_from_string("audio/x-raw,format=S16LE,layout=interleaved,rate=44100,channels=2");
  /* max-bytes and min-latency as WebKit's: two quanta, and the 20 ms its
   * pipeline reported on the console. */
  g_object_set(src, "caps", caps, "is-live", (gboolean)live, "max-bytes", (guint64)(2 * QUANTUM * 4),
               "min-latency", (gint64)(live ? 20 * GST_MSECOND : -1), NULL);
  gst_element_set_state(pipeline, GST_STATE_PLAYING);

  const guint64 total = (guint64)RATE * SECONDS;
  const guint chunk = live ? QUANTUM : 4410;
  for(guint64 at = 0; at < total; at += chunk)
    gst_app_src_push_buffer(GST_APP_SRC(src), tone(at, MIN(chunk, total - at)));
  gst_app_src_end_of_stream(GST_APP_SRC(src));

  GstBus* bus = gst_element_get_bus(pipeline);
  GstMessage* msg = gst_bus_timed_pop_filtered(bus, 20 * GST_SECOND, GST_MESSAGE_EOS | GST_MESSAGE_ERROR);
  const int ok = msg && GST_MESSAGE_TYPE(msg) == GST_MESSAGE_EOS;
  g_usleep(200000); /* what is still in the ring */
  gst_element_set_state(pipeline, GST_STATE_NULL);
  quit = 1;
  pthread_join(reader, NULL);
  shm_unlink(AUDIO_RING_SHM);

  const double share = heard / (48000.0 * SECONDS);
  printf("%s: heard %5.1f%% of %d s of tone%s\n", live ? "live" : "file", 100 * share, SECONDS,
         ok ? "" : " (no EOS)");
  return ok && share > 0.9 ? 0 : 1;
}
