#include "usb_audio.h"

#include <Arduino.h>
#include <Adafruit_TinyUSB.h>

namespace usb_audio {

namespace {

constexpr uint32_t SAMPLE_RATE = 48000;
constexpr uint8_t CHANNELS = 2;
constexpr uint8_t BYTES_PER_SAMPLE = 2;

// UAC2 entity ids
constexpr uint8_t ID_INPUT_TERM = 1;
constexpr uint8_t ID_OUTPUT_TERM = 3;
constexpr uint8_t ID_CLOCK = 4;

// Input terminal -> USB streaming output terminal, one fixed 48 kHz clock.
// No feature unit: level is set on the device (VOLUME), not by the host.
constexpr uint16_t AC_ENTITIES_LEN = TUD_AUDIO20_DESC_CLK_SRC_LEN +
                                     TUD_AUDIO20_DESC_INPUT_TERM_LEN +
                                     TUD_AUDIO20_DESC_OUTPUT_TERM_LEN;
constexpr uint16_t DESC_LEN =
    TUD_AUDIO20_DESC_IAD_LEN + TUD_AUDIO20_DESC_STD_AC_LEN +
    TUD_AUDIO20_DESC_CS_AC_LEN + AC_ENTITIES_LEN +
    TUD_AUDIO20_DESC_STD_AS_LEN + TUD_AUDIO20_DESC_STD_AS_LEN +
    TUD_AUDIO20_DESC_CS_AS_INT_LEN + TUD_AUDIO20_DESC_TYPE_I_FORMAT_LEN +
    TUD_AUDIO20_DESC_STD_AS_ISO_EP_LEN + TUD_AUDIO20_DESC_CS_AS_ISO_EP_LEN;

constexpr uint32_t CHANNEL_CONFIG =
    AUDIO20_CHANNEL_CONFIG_FRONT_LEFT | AUDIO20_CHANNEL_CONFIG_FRONT_RIGHT;

class AudioInterface : public Adafruit_USBD_Interface {
public:
    uint16_t getInterfaceDescriptor(uint8_t itfnum_deprecated, uint8_t *buf,
                                    uint16_t bufsize) override {
        (void)itfnum_deprecated;

        // null buffer is used to get the length of descriptor only
        if (!buf) return DESC_LEN;
        if (bufsize < DESC_LEN) return 0;

        uint8_t itfnum = TinyUSBDevice.allocInterface(2);
        uint8_t ep_in = TinyUSBDevice.allocEndpoint(TUSB_DIR_IN);

        uint8_t desc[] = {
            TUD_AUDIO20_DESC_IAD(itfnum, 2, 0),
            TUD_AUDIO20_DESC_STD_AC(itfnum, 0, _strid),
            TUD_AUDIO20_DESC_CS_AC(0x0200, AUDIO20_FUNC_MUSICAL_INSTRUMENT,
                                   AC_ENTITIES_LEN, 0),
            TUD_AUDIO20_DESC_CLK_SRC(
                ID_CLOCK, AUDIO20_CLOCK_SOURCE_ATT_INT_FIX_CLK,
                (AUDIO20_CTRL_R << AUDIO20_CLOCK_SOURCE_CTRL_CLK_FRQ_POS) |
                    (AUDIO20_CTRL_R << AUDIO20_CLOCK_SOURCE_CTRL_CLK_VAL_POS),
                ID_INPUT_TERM, 0),
            TUD_AUDIO20_DESC_INPUT_TERM(
                ID_INPUT_TERM, AUDIO_TERM_TYPE_EXTERNAL_LINE_CONNECTOR, 0,
                ID_CLOCK, CHANNELS, CHANNEL_CONFIG, 0, 0, 0),
            TUD_AUDIO20_DESC_OUTPUT_TERM(
                ID_OUTPUT_TERM, AUDIO_TERM_TYPE_USB_STREAMING, 0,
                ID_INPUT_TERM, ID_CLOCK, 0, 0),
            // alt 0: zero bandwidth, alt 1: streaming
            TUD_AUDIO20_DESC_STD_AS_INT((uint8_t)(itfnum + 1), 0, 0, 0),
            TUD_AUDIO20_DESC_STD_AS_INT((uint8_t)(itfnum + 1), 1, 1, 0),
            TUD_AUDIO20_DESC_CS_AS_INT(
                ID_OUTPUT_TERM, AUDIO20_CTRL_NONE, AUDIO20_FORMAT_TYPE_I,
                AUDIO20_DATA_FORMAT_TYPE_I_PCM, CHANNELS, CHANNEL_CONFIG, 0),
            TUD_AUDIO20_DESC_TYPE_I_FORMAT(BYTES_PER_SAMPLE,
                                           BYTES_PER_SAMPLE * 8),
            // asynchronous: the sample clock is the I2S clock, not USB SOF
            TUD_AUDIO20_DESC_STD_AS_ISO_EP(
                ep_in,
                (uint8_t)(TUSB_XFER_ISOCHRONOUS |
                          TUSB_ISO_EP_ATT_ASYNCHRONOUS | TUSB_ISO_EP_ATT_DATA),
                CFG_TUD_AUDIO_FUNC_1_EP_IN_SZ_MAX, 1),
            TUD_AUDIO20_DESC_CS_AS_ISO_EP(
                AUDIO20_CS_AS_ISO_DATA_EP_ATT_NON_MAX_PACKETS_OK,
                AUDIO20_CTRL_NONE,
                AUDIO20_CS_AS_ISO_DATA_EP_LOCK_DELAY_UNIT_UNDEFINED, 0),
        };
        static_assert(sizeof(desc) == DESC_LEN, "audio descriptor length");
        memcpy(buf, desc, sizeof(desc));
        return DESC_LEN;
    }
};

AudioInterface audio_itf;

// With CDC + MIDI + audio the configuration descriptor outgrows the
// 256 bytes Adafruit_USBD_Device has built in.
uint8_t config_buf[512];

// Single-producer (audio core) / single-consumer (USB, core 0) frame
// queue. It is the elastic buffer between the I2S sample clock and the
// USB frame clock; TinyUSB's own FIFO only ever holds the next packet.
constexpr uint32_t RING_FRAMES = 1024;  // power of two, ~21 ms
constexpr uint32_t RING_MASK = RING_FRAMES - 1;
int16_t ring[RING_FRAMES * CHANNELS];
volatile uint32_t ring_head = 0;  // written by push()
volatile uint32_t ring_tail = 0;  // written by next_packet()

// Packet pacing. One packet per 1 ms USB frame carries 48 frames, or 47 /
// 49 while the queue is off target, which is how an asynchronous endpoint
// follows a sample clock that drifts against the host's.
// The I2S writer releases the audio core in bursts of a whole DMA buffer
// (256 frames), so the fill level swings by that much; the dead band has
// to be wider than half the swing.
constexpr uint32_t FRAMES_PER_PACKET = SAMPLE_RATE / 1000;
constexpr uint32_t FILL_TARGET = 384;  // ~8 ms latency
constexpr uint32_t FILL_DEADBAND = 160;
volatile bool rebuffer = true;  // (re)start: wait for FILL_TARGET frames

void write_frames(uint32_t tail, uint32_t n) {
    constexpr uint32_t FRAME_BYTES = CHANNELS * BYTES_PER_SAMPLE;
    uint32_t first = n < RING_FRAMES - tail ? n : RING_FRAMES - tail;
    tud_audio_write(&ring[tail * CHANNELS], (uint16_t)(first * FRAME_BYTES));
    if (n > first) tud_audio_write(ring, (uint16_t)((n - first) * FRAME_BYTES));
}

// Load the packet for the next USB frame into TinyUSB's FIFO.
void next_packet() {
    uint32_t head = ring_head;
    uint32_t tail = ring_tail;
    uint32_t level = (head - tail) & RING_MASK;

    if (rebuffer) {
        if (level < FILL_TARGET) return;
        // drop what piled up while nobody was listening
        tail = (head - FILL_TARGET) & RING_MASK;
        level = FILL_TARGET;
        rebuffer = false;
    }

    uint32_t n = FRAMES_PER_PACKET;
    if (level > FILL_TARGET + FILL_DEADBAND) n++;
    else if (level < FILL_TARGET - FILL_DEADBAND) n--;
    if (level < n) {  // underrun (audio core stalled): start over
        rebuffer = true;
        return;
    }
    write_frames(tail, n);
    ring_tail = (tail + n) & RING_MASK;
}

}  // namespace

void begin(const char *name) {
    TinyUSBDevice.setConfigurationBuffer(config_buf, sizeof(config_buf));
    audio_itf.setStringDescriptor(name);
    TinyUSBDevice.addInterface(audio_itf);
}

void push(int16_t l, int16_t r) {
    uint32_t head = ring_head;
    uint32_t next = (head + 1) & RING_MASK;
    if (next == ring_tail) return;  // full (host not listening): drop
    ring[head * CHANNELS] = l;
    ring[head * CHANNELS + 1] = r;
    ring_head = next;
}

}  // namespace usb_audio

// ---------- TinyUSB audio class callbacks ----------

// Host opened (alt 1) or closed (alt 0) the stream.
bool tud_audio_set_itf_cb(uint8_t rhport,
                          tusb_control_request_t const *p_request) {
    (void)rhport;
    (void)p_request;
    tud_audio_clear_ep_in_ff();
    usb_audio::rebuffer = true;
    return true;
}

// Called once per USB frame after the previous packet went out.
bool tud_audio_tx_done_isr(uint8_t rhport, uint16_t n_bytes_sent,
                           uint8_t func_id, uint8_t ep_in,
                           uint8_t cur_alt_setting) {
    (void)rhport;
    (void)n_bytes_sent;
    (void)func_id;
    (void)ep_in;
    (void)cur_alt_setting;
    usb_audio::next_packet();
    return true;
}

// The only entity with controls is the clock source: fixed 48 kHz, always
// valid.
bool tud_audio_get_req_entity_cb(uint8_t rhport,
                                 tusb_control_request_t const *p_request) {
    uint8_t entity = TU_U16_HIGH(p_request->wIndex);
    uint8_t ctrl = TU_U16_HIGH(p_request->wValue);
    if (entity != usb_audio::ID_CLOCK) return false;

    if (ctrl == AUDIO20_CS_CTRL_SAM_FREQ) {
        if (p_request->bRequest == AUDIO20_CS_REQ_CUR) {
            audio20_control_cur_4_t cur = {(int32_t)usb_audio::SAMPLE_RATE};
            return tud_audio_buffer_and_schedule_control_xfer(
                rhport, p_request, &cur, sizeof(cur));
        }
        if (p_request->bRequest == AUDIO20_CS_REQ_RANGE) {
            audio20_control_range_4_n_t(1) range;
            range.wNumSubRanges = 1;
            range.subrange[0].bMin = (int32_t)usb_audio::SAMPLE_RATE;
            range.subrange[0].bMax = (int32_t)usb_audio::SAMPLE_RATE;
            range.subrange[0].bRes = 0;
            return tud_audio_buffer_and_schedule_control_xfer(
                rhport, p_request, &range, sizeof(range));
        }
    } else if (ctrl == AUDIO20_CS_CTRL_CLK_VALID &&
               p_request->bRequest == AUDIO20_CS_REQ_CUR) {
        audio20_control_cur_1_t valid = {1};
        return tud_audio_buffer_and_schedule_control_xfer(
            rhport, p_request, &valid, sizeof(valid));
    }
    return false;
}
