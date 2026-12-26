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

// ps5audiosrc: the PS5's microphone for GStreamer, through sceAudioIn, and
// the device provider that lists it, which is how WebKit's getUserMedia finds
// a microphone. The system picks the input (the controller's microphone or a
// headset), as set in Settings > Sound > Microphone, so there is one device.
//
// Only an app may open the input (a payload gets 0x809b0081, poc/mic), so
// this captures in the title's WebProcess and nowhere else.
//
// 48 kHz mono S16 in blocks of 256 frames (5.3 ms); sceAudioInInput() blocks
// until the next block, so the port is the clock. The calls and limits are
// those of https://github.com/phantomptr/ps5upload/blob/main/apps/play/docs/MIC.md

#include <gst/audio/gstaudiosrc.h>
#include <stdint.h>
#include <string.h>

int32_t sceAudioInInit(void);
int32_t sceAudioInOpen(int32_t user, int32_t type, int32_t index,
                       uint32_t frames, uint32_t rate, uint32_t param);
int32_t sceAudioInInput(int32_t handle, void* samples);
int32_t sceAudioInClose(int32_t handle);
int32_t sceUserServiceGetInitialUser(int32_t* user);

#define PORT_TYPE_GENERAL 1
#define PARAM_S16_MONO    0
#define RATE              48000
#define BLOCK_FRAMES      256
#define BLOCK_BYTES       (BLOCK_FRAMES * 2)
#define CAPS "audio/x-raw, format = (string) S16LE, layout = (string) " \
             "interleaved, rate = (int) 48000, channels = (int) 1"

GST_DEBUG_CATEGORY_STATIC(ps5_audio_src_debug);
#define GST_CAT_DEFAULT ps5_audio_src_debug

// The open ports (handle + 1; 0 is free), closed by a crashing WebProcess
// before it exits: an audio port left open has hung the console's sound. One
// per recording: each getUserMedia() makes its own source.
#define MAX_PORTS 8

static int32_t open_ports[MAX_PORTS];

#ifdef BROWSERPS5_CRASH_HOOK
void browserps5_crash_hook(void (*hook)(void));

// In a signal handler: no locks, no allocation.
static void
close_open_ports(void) {
  for(int i = 0; i < MAX_PORTS; i++) {
    int32_t port = __atomic_exchange_n(&open_ports[i], 0, __ATOMIC_ACQ_REL);
    if(port) {
      sceAudioInClose(port - 1);
    }
  }
}
#endif

// One entry of open_ports from a value to another: 0 to a port's, and back.
static void
port_note(int32_t from, int32_t to) {
  for(int i = 0; i < MAX_PORTS; i++) {
    int32_t expected = from;
    if(__atomic_compare_exchange_n(&open_ports[i], &expected, to, 0,
                                   __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
      return;
    }
  }
}

typedef struct {
  GstAudioSrc parent;
  int32_t handle;
  guint8 block[BLOCK_BYTES];
  guint left;  // bytes of block not handed out yet
} Ps5AudioSrc;

typedef struct {
  GstAudioSrcClass parent_class;
} Ps5AudioSrcClass;

GType ps5_audio_src_get_type(void);
G_DEFINE_TYPE(Ps5AudioSrc, ps5_audio_src, GST_TYPE_AUDIO_SRC)

static GstStaticPadTemplate src_template = GST_STATIC_PAD_TEMPLATE(
    "src", GST_PAD_SRC, GST_PAD_ALWAYS, GST_STATIC_CAPS(CAPS));

static gboolean
ps5_audio_src_prepare(GstAudioSrc* src, GstAudioRingBufferSpec* spec) {
  Ps5AudioSrc* self = (Ps5AudioSrc*)src;
  int32_t ret = sceAudioInInit();  // 0x8026000c and ..0e: done already
  if(ret < 0 && ret != (int32_t)0x8026000c && ret != (int32_t)0x8026000e) {
    GST_ELEMENT_ERROR(src, RESOURCE, OPEN_READ, (NULL),
                      ("sceAudioInInit: 0x%08x", (unsigned)ret));
    return FALSE;
  }
  int32_t user = -1;
  ret = sceUserServiceGetInitialUser(&user);
  if(ret < 0) {
    GST_ELEMENT_ERROR(src, RESOURCE, OPEN_READ, (NULL),
                      ("sceUserServiceGetInitialUser: 0x%08x", (unsigned)ret));
    return FALSE;
  }
  self->handle = sceAudioInOpen(user, PORT_TYPE_GENERAL, 0, BLOCK_FRAMES, RATE,
                                PARAM_S16_MONO);
  if(self->handle < 0) {
    GST_ELEMENT_ERROR(src, RESOURCE, OPEN_READ, (NULL),
                      ("sceAudioInOpen: 0x%08x", (unsigned)self->handle));
    return FALSE;
  }
#ifdef BROWSERPS5_CRASH_HOOK
  browserps5_crash_hook(close_open_ports);
#endif
  port_note(0, self->handle + 1);
  self->left = 0;
  spec->segsize = BLOCK_BYTES;
  spec->segtotal = 16;  // 85 ms the reader may fall behind
  GST_INFO_OBJECT(src, "port %d", self->handle);
  return TRUE;
}

static gboolean
ps5_audio_src_unprepare(GstAudioSrc* src) {
  Ps5AudioSrc* self = (Ps5AudioSrc*)src;
  if(self->handle >= 0) {
    port_note(self->handle + 1, 0);
    int32_t ret = sceAudioInClose(self->handle);
    GST_INFO_OBJECT(src, "closed port %d: 0x%08x", self->handle, (unsigned)ret);
  }
  self->handle = -1;
  return TRUE;
}

static guint
ps5_audio_src_read(GstAudioSrc* src, gpointer data, guint length,
                   GstClockTime* timestamp) {
  Ps5AudioSrc* self = (Ps5AudioSrc*)src;
  guint8* out = data;
  guint done = 0;
  (void)timestamp;
  while(done < length) {
    if(!self->left) {
      if(sceAudioInInput(self->handle, self->block) < 0) {
        // No block: silence at the pace of real time, so nothing spins.
        memset(self->block, 0, BLOCK_BYTES);
        g_usleep(G_USEC_PER_SEC * BLOCK_FRAMES / RATE);
      }
      self->left = BLOCK_BYTES;
    }
    guint n = MIN(self->left, length - done);
    memcpy(out + done, self->block + BLOCK_BYTES - self->left, n);
    self->left -= n;
    done += n;
  }
  return done;
}

static void
ps5_audio_src_class_init(Ps5AudioSrcClass* klass) {
  GstElementClass* element = GST_ELEMENT_CLASS(klass);
  GstAudioSrcClass* audio = GST_AUDIO_SRC_CLASS(klass);
  gst_element_class_add_static_pad_template(element, &src_template);
  gst_element_class_set_static_metadata(element, "PS5 microphone",
      "Source/Audio", "Captures through sceAudioIn", "BrowserPS5");
  audio->prepare = ps5_audio_src_prepare;
  audio->unprepare = ps5_audio_src_unprepare;
  audio->read = ps5_audio_src_read;
}

static void
ps5_audio_src_init(Ps5AudioSrc* self) {
  self->handle = -1;
}

// The device: what WebKit lists and makes its source from.
typedef struct {
  GstDevice parent;
} Ps5Mic;

typedef struct {
  GstDeviceClass parent_class;
} Ps5MicClass;

GType ps5_mic_get_type(void);
G_DEFINE_TYPE(Ps5Mic, ps5_mic, GST_TYPE_DEVICE)

static GstElement*
ps5_mic_create_element(GstDevice* device, const gchar* name) {
  (void)device;
  return gst_element_factory_make("ps5audiosrc", name);
}

static void
ps5_mic_class_init(Ps5MicClass* klass) {
  GST_DEVICE_CLASS(klass)->create_element = ps5_mic_create_element;
}

static void
ps5_mic_init(Ps5Mic* self) {
  (void)self;
}

typedef struct {
  GstDeviceProvider parent;
} Ps5MicProvider;

typedef struct {
  GstDeviceProviderClass parent_class;
} Ps5MicProviderClass;

GType ps5_mic_provider_get_type(void);
G_DEFINE_TYPE(Ps5MicProvider, ps5_mic_provider, GST_TYPE_DEVICE_PROVIDER)

// No start(): nothing watches for devices, so GStreamer asks this once.
static GList*
ps5_mic_provider_probe(GstDeviceProvider* provider) {
  (void)provider;
  GstCaps* caps = gst_caps_from_string(CAPS);
  GstStructure* properties = gst_structure_new("properties",
      "persistent-id", G_TYPE_STRING, "browserps5-microphone", NULL);
  GstDevice* mic = g_object_new(ps5_mic_get_type(),
      "display-name", "Microphone", "device-class", "Audio/Source",
      "caps", caps, "properties", properties, NULL);
  gst_structure_free(properties);
  gst_caps_unref(caps);
  return g_list_prepend(NULL, mic);
}

static void
ps5_mic_provider_class_init(Ps5MicProviderClass* klass) {
  GstDeviceProviderClass* provider = GST_DEVICE_PROVIDER_CLASS(klass);
  provider->probe = ps5_mic_provider_probe;
  gst_device_provider_class_set_static_metadata(provider, "PS5 microphone",
      "Source/Audio", "Lists the PS5's microphone", "BrowserPS5");
}

static void
ps5_mic_provider_init(Ps5MicProvider* self) {
  (void)self;
}

gboolean
browserps5_audio_src_register(void) {
  GST_DEBUG_CATEGORY_INIT(ps5_audio_src_debug, "ps5audiosrc", 0,
                          "PS5 microphone");
  // The monitor skips providers of no rank.
  return gst_element_register(NULL, "ps5audiosrc", GST_RANK_NONE,
                              ps5_audio_src_get_type())
      && gst_device_provider_register(NULL, "ps5micprovider", GST_RANK_PRIMARY,
                                      ps5_mic_provider_get_type());
}
