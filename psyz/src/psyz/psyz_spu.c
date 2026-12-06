#include <psyz.h>
#include <psyz/log.h>
#include <assert.h>
#include <string.h>
#include "spu_voice.h"

#if defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
_Static_assert(sizeof(SPU_RXX) == 0x200, "SPU_RXX must be 0x200 bytes");
_Static_assert(
    sizeof(union SpuUnion) == sizeof(SPU_RXX), "SpuUnion must alias SPU_RXX");
#endif

#define N_CHANNELS 2                      // stereo interleaved
#define CD_RING_FRAMES 4096               // must be power of 2
#define CD_RING_MASK (CD_RING_FRAMES - 1) // ring wrapper
#define CD_RING_LOW_WATER 1024            // refill when short of N frames

// Full SPU state
static struct {
    u8 ram[PSYZ_SPU_RAM_SIZE];

    // Transfer address (byte address into SPU RAM)
    unsigned transfer_addr;

    // Capture buffer position
    u16 capture_pos;

    unsigned reverb_cur;
    unsigned reverb_phase;
    int noise_timer;
    u16 noise_level;
    short reverb_input[2][64];
    short reverb_output[2][64];

    VoiceState voice[PSYZ_SPU_NUM_VOICES];
    short main_volume[2];

    // CD audio ring buffer, refilled by Psyz_CdPullSamples
    short cd_ring[CD_RING_FRAMES * N_CHANNELS];
    unsigned cd_ring_read;
    unsigned cd_ring_count; // number of valid frames in ring

    u8 initialized;
} spu;

u8* Psyz_SpuGetRam(void) { return spu.ram; }

void Psyz_SpuInit(void) {
    Psyz_AudioLock();
    if (!spu.initialized) {
        memset(&spu, 0, sizeof(spu));
        spu.initialized = 1;
        INFOF("SPU emulation initialized");
    }
    Psyz_AudioUnlock();
}

static void spu_reset(void) {
    _spu_RXX->rxx.spustat = 0;
    for (int v = 0; v < PSYZ_SPU_NUM_VOICES; v++) {
        _spu_RXX->rxx.voice[v].volumex = 0;
    }
    memset(&spu, 0, sizeof(spu));
}

static void spu_reset_hot(void) {
    u8 saved_ram[PSYZ_SPU_RAM_SIZE];
    memcpy(saved_ram, spu.ram, PSYZ_SPU_RAM_SIZE);
    spu_reset();
    memcpy(spu.ram, saved_ram, PSYZ_SPU_RAM_SIZE);
}

void Psyz_SpuReset(int hot) {
    Psyz_AudioLock();
    if (hot) {
        spu_reset_hot();
    } else {
        spu_reset();
    }
    spu.initialized = 1;
    Psyz_AudioUnlock();
}

void Psyz_SpuSetTransferAddr(unsigned int addr) {
    Psyz_AudioLock();
    spu.transfer_addr = addr & (PSYZ_SPU_RAM_SIZE - 1);
    Psyz_AudioUnlock();
}

unsigned int Psyz_SpuGetTransferAddr(void) {
    Psyz_AudioLock();
    unsigned int address = spu.transfer_addr;
    Psyz_AudioUnlock();
    return address;
}

void Psyz_SpuFifoWrite(unsigned short word) {
    Psyz_AudioLock();
#ifdef PLATFORM_LE
    *(unsigned short*)&spu.ram[spu.transfer_addr] = word;
#else
    spu.ram[spu.transfer_addr] = (unsigned char)(word & 0xFF);
    spu.ram[spu.transfer_addr + 1] = (unsigned char)((word >> 8) & 0xFF);
#endif
    spu.transfer_addr = (spu.transfer_addr + 2) & (PSYZ_SPU_RAM_SIZE - 1);
    Psyz_AudioUnlock();
}

void Psyz_SpuFifoWriteBulk(const unsigned char* src, unsigned int size) {
    Psyz_AudioLock();
    Psyz_SpuMemWrite(spu.transfer_addr, src, size);
    spu.transfer_addr = (spu.transfer_addr + size) & (PSYZ_SPU_RAM_SIZE - 1);
    Psyz_AudioUnlock();
}

void Psyz_SpuMemRead(unsigned int offset, void* dst, unsigned int size) {
    Psyz_AudioLock();
    unsigned int start = offset & (PSYZ_SPU_RAM_SIZE - 1);
    unsigned int head = PSYZ_SPU_RAM_SIZE - start;
    if (size <= head) {
        memcpy(dst, &spu.ram[start], size);
    } else {
        memcpy(dst, &spu.ram[start], head);
        memcpy((unsigned char*)dst + head, &spu.ram[0], size - head);
    }
    Psyz_AudioUnlock();
}

void Psyz_SpuMemWrite(unsigned int offset, const void* src, unsigned int size) {
    Psyz_AudioLock();
    unsigned int start = offset & (PSYZ_SPU_RAM_SIZE - 1);
    unsigned int head = PSYZ_SPU_RAM_SIZE - start;
    if (size <= head) {
        memcpy(&spu.ram[start], src, size);
    } else {
        memcpy(&spu.ram[start], src, head);
        memcpy(&spu.ram[0], (const unsigned char*)src + head, size - head);
    }
    Psyz_AudioUnlock();
}

static void spu_key_on_voice(int v) {
    spu_voice_key_on(&spu.voice[v], &_spu_RXX->rxx.voice[v]);
    spu.voice[v].delay_ticks = ENV_KEYON_DELAY_TICKS - 1;
}

void Psyz_SpuWrite(unsigned int reg_offset, unsigned short value) {
    if (reg_offset >= sizeof(SPU_RXX) || (reg_offset & 1)) {
        WARNF("Psyz_SpuWrite: bad offset 0x%X", reg_offset);
        return;
    }
    if (reg_offset == offsetof(SPU_RXX, spustat)) { // read-only
        return;
    }
    // Register strobes latch at a sample boundary. Serialize their pending
    // flags with mixing; a retrigger must retain the current output sample.
    Psyz_AudioLock();
    _spu_RXX->raw[reg_offset >> 1] = value;
    // MSVC's C-mode offsetof is not an integer constant expression, so it
    // cannot appear in a case label. Use an if-chain instead.
    if (reg_offset == offsetof(SPU_RXX, key_on[0])) { // voices 0..15
        for (int v = 0; v < 16; v++) {
            if (value & (1u << v))
                spu.voice[v].key_on_pending = 1;
        }
    } else if (reg_offset == offsetof(SPU_RXX, key_on[1])) { // voices 16..23
        for (int v = 0; v < 8; v++) {
            if (value & (1u << v))
                spu.voice[16 + v].key_on_pending = 1;
        }
    } else if (reg_offset == offsetof(SPU_RXX, key_off[0])) { // voices 0..15
        for (int v = 0; v < 16; v++) {
            if (value & (1u << v))
                spu.voice[v].key_off = 1;
        }
    } else if (reg_offset == offsetof(SPU_RXX, key_off[1])) { // voices 16..23
        for (int v = 0; v < 8; v++) {
            if (value & (1u << v))
                spu.voice[16 + v].key_off = 1;
        }
    } else if (reg_offset == offsetof(SPU_RXX, trans_addr)) {
        Psyz_SpuSetTransferAddr((unsigned)value << 3);
    } else if (reg_offset == offsetof(SPU_RXX, rev_work_addr)) {
        spu.reverb_cur = ((unsigned)value << 3) & 0x7FFFF;
    } else if (reg_offset == offsetof(SPU_RXX, trans_fifo)) {
        Psyz_SpuFifoWrite(value);
    }
    Psyz_AudioUnlock();
}

unsigned short Psyz_SpuRead(unsigned int reg_offset) {
    if (reg_offset >= sizeof(SPU_RXX) || (reg_offset & 1)) {
        WARNF("Psyz_SpuRead: bad offset 0x%X", reg_offset);
        return 0;
    }
    Psyz_AudioLock();
    unsigned short value;
    // offsetof is not an ICE under MSVC C mode, so it cannot be a case label.
    if (reg_offset == offsetof(SPU_RXX, trans_addr)) {
        value = (unsigned short)((spu.transfer_addr >> 3) & 0xFFFF);
    } else if (reg_offset == offsetof(SPU_RXX, spustat)) {
        // lower 6 bits mirror SPUCNT's low bits
        // bit 11, capture-buffer half-pointer, flipped by spu_tick.
        value = (_spu_RXX->rxx.spucnt & 0x3F) |
                (_spu_RXX->rxx.spustat & (1u << 11));
    } else {
        value = _spu_RXX->raw[reg_offset >> 1];
    }
    Psyz_AudioUnlock();
    return value;
}

static void write_capture(unsigned int idx, short val) {
    unsigned int addr = (idx * 0x400) | spu.capture_pos;
    if (addr < PSYZ_SPU_RAM_SIZE) {
        *(short*)&spu.ram[addr] = val;
    }
}

static inline int voice_vol(unsigned short reg) {
    if (reg & 0x8000) {
        // https://problemkaputt.de/psxspx-spu-volume-and-adsr-generator.htm
        LOG_ONCE("voice volume bit15 not implemented");
        return 0;
    }
    return (short)((reg & 0x7FFF) << 1);
}

static inline int spu_s16(u16 value) { return (short)value; }

static unsigned reverb_address(u16 raw_offset, int extra_bytes) {
    unsigned base = ((unsigned)_spu_RXX->rxx.rev_work_addr << 3) & 0x7FFFF;
    unsigned addr = spu.reverb_cur + ((unsigned)raw_offset << 3) + extra_bytes;
    addr &= 0x7FFFF;
    if (addr < base)
        addr = base + addr;
    return addr & 0x7FFFF;
}

static short reverb_read(u16 offset, int extra_bytes) {
    unsigned addr = reverb_address(offset, extra_bytes);
    return (short)(spu.ram[addr] | (spu.ram[(addr + 1) & 0x7FFFF] << 8));
}

static void reverb_write(u16 offset, int value) {
    unsigned addr;
    short sample;
    if (!(_spu_RXX->rxx.spucnt & SPU_CTRL_MASK_REVERB_MASTER_ENABLE))
        return;
    addr = reverb_address(offset, 0);
    sample = clamp16(value);
    spu.ram[addr] = (u8)sample;
    spu.ram[(addr + 1) & 0x7FFFF] = (u8)((u16)sample >> 8);
}

static int reverb_mul(int sample, u16 coefficient) {
    return (sample * spu_s16(coefficient)) >> 15;
}

// Reverb retains one fractional bit across the paired products, then
// rounds their sum. Truncating each product at 15 bits biases the tail.
static int reverb_product14(int sample, int coefficient) {
    return (int)(((int64_t)sample * coefficient) >> 14);
}

static int reverb_inverse_phase(u16 coefficient) {
    int value = spu_s16(coefficient);
    return value == -32768 ? 32767 : -value;
}

static int reverb_iir_previous(int sample, int alpha) {
    if (alpha == -32768)
        return sample == -32768 ? 0 : reverb_product14(sample, -65536);
    return reverb_product14(sample, 32768 - alpha);
}

static short reverb_process_channel(unsigned channel, int sample) {
    SPU_RXX* r = (SPU_RXX*)&_spu_RXX->rxx;
    const u16 same_src[2] = {r->dLSAME, r->dRSAME};
    const u16 diff_src[2] = {r->dRDIFF, r->dLDIFF};
    const u16 same_dst[2] = {r->mLSAME, r->mRSAME};
    const u16 diff_dst[2] = {r->mLDIFF, r->mRDIFF};
    const u16 comb1[2] = {r->mLCOMB1, r->mRCOMB1};
    const u16 comb2[2] = {r->mLCOMB2, r->mRCOMB2};
    const u16 comb3[2] = {r->mLCOMB3, r->mRCOMB3};
    const u16 comb4[2] = {r->mLCOMB4, r->mRCOMB4};
    const u16 apf1[2] = {r->mLAPF1, r->mRAPF1};
    const u16 apf2[2] = {r->mLAPF2, r->mRAPF2};
    const u16 in_coef[2] = {r->vLIN, r->vRIN};
    {
        int iir_input_a = clamp16(
            (reverb_product14(
                 reverb_read(same_src[channel], 0), spu_s16(r->vWALL)) +
             reverb_product14(sample, spu_s16(in_coef[channel]))) >>
            1);
        int iir_input_b = clamp16(
            (reverb_product14(
                 reverb_read(diff_src[channel], 0), spu_s16(r->vWALL)) +
             reverb_product14(sample, spu_s16(in_coef[channel]))) >>
            1);
        int previous_a = reverb_read(same_dst[channel], -2);
        int previous_b = reverb_read(diff_dst[channel], -2);
        int alpha = spu_s16(r->vIIR);
        int iir_a = clamp16((reverb_product14(iir_input_a, alpha) +
                             reverb_iir_previous(previous_a, alpha)) >>
                            1);
        int iir_b = clamp16((reverb_product14(iir_input_b, alpha) +
                             reverb_iir_previous(previous_b, alpha)) >>
                            1);
        int accumulator;
        int feedback_a;
        int feedback_b;
        int mix_a;
        int mix_b;

        reverb_write(same_dst[channel], iir_a);
        reverb_write(diff_dst[channel], iir_b);
        accumulator =
            reverb_product14(
                reverb_read(comb1[channel], 0), spu_s16(r->vCOMB1)) +
            reverb_product14(
                reverb_read(comb2[channel], 0), spu_s16(r->vCOMB2)) +
            reverb_product14(
                reverb_read(comb3[channel], 0), spu_s16(r->vCOMB3)) +
            reverb_product14(
                reverb_read(comb4[channel], 0), spu_s16(r->vCOMB4));
        feedback_a = reverb_read((u16)(apf1[channel] - r->dAPF1), 0);
        feedback_b = reverb_read((u16)(apf2[channel] - r->dAPF2), 0);
        mix_a = clamp16(
            (accumulator +
             reverb_product14(feedback_a, reverb_inverse_phase(r->vAPF1))) >>
            1);
        mix_b = clamp16(
            feedback_a +
            ((reverb_product14(mix_a, spu_s16(r->vAPF1)) +
              reverb_product14(feedback_b, reverb_inverse_phase(r->vAPF2))) >>
             1));
        sample = clamp16(feedback_b + reverb_mul(mix_b, r->vAPF2));
        reverb_write(apf1[channel], mix_a);
        reverb_write(apf2[channel], mix_b);
    }

    // One channel is calculated per 44.1 kHz tick. Both share a work
    // cursor, which advances after the right channel calculation.
    if (channel == 1) {
        spu.reverb_cur = (spu.reverb_cur + 2) & 0x7FFFF;
        if (spu.reverb_cur < ((unsigned)r->rev_work_addr << 3))
            spu.reverb_cur = (unsigned)r->rev_work_addr << 3;
    }
    return (short)sample;
}

// Hardware half-band filter, documented in the SPU reverb specification.
// Input is decimated by two; output inserts zeroes and doubles filter gain.
static const short reverb_fir[39] = {
    -1,   0, 2,     0, -10,   0,     35,    0, -103,  0, 266,  0, -616, 0,
    1332, 0, -2960, 0, 10246, 16384, 10246, 0, -2960, 0, 1332, 0, -616, 0,
    266,  0, -103,  0, 35,    0,     -10,   0, 2,     0, -1};

static int reverb_filter(const short history[64], unsigned cursor, int shift) {
    int sum = 0;
    for (unsigned tap = 0; tap < 39; ++tap)
        sum += reverb_fir[tap] * history[(cursor - tap) & 63];
    return clamp16(sum >> shift);
}

static void reverb_tick(int input_left, int input_right, int output[2]) {
    unsigned cursor = spu.reverb_phase;
    spu.reverb_input[0][cursor] = clamp16(input_left);
    spu.reverb_input[1][cursor] = clamp16(input_right);
    spu.reverb_output[0][cursor] = 0;
    spu.reverb_output[1][cursor] = 0;
    unsigned channel = (cursor & 1) ? 0 : 1;
    int downsampled = reverb_filter(spu.reverb_input[channel], cursor, 15);
    spu.reverb_output[channel][cursor] =
        reverb_process_channel(channel, downsampled);
    output[0] = reverb_filter(spu.reverb_output[0], cursor, 14);
    output[1] = reverb_filter(spu.reverb_output[1], cursor, 14);
    spu.reverb_phase = (cursor + 1) & 63;
}

// generate one frame at 44100hz with voices mix, cd playback and volume control
static void spu_tick(short* out) {
    SPU_RXX* rxx = (SPU_RXX*)&_spu_RXX->rxx;
    unsigned short spucnt = rxx->spucnt;

    // accumulate frame to each separate channels
    int left_sum = 0, right_sum = 0;
    int reverb_input_left = 0, reverb_input_right = 0;
    int reverb_output[2];

    // Pre-fill CD ring buffer if running low
    if (spu.cd_ring_count < CD_RING_LOW_WATER) {
        size_t space = CD_RING_FRAMES - spu.cd_ring_count;
        size_t write_pos =
            (spu.cd_ring_read + spu.cd_ring_count) & CD_RING_MASK;
        // Fill into contiguous chunk up to end of array
        size_t chunk = CD_RING_FRAMES - write_pos;
        if (chunk > space)
            chunk = space;
        size_t got = Psyz_CdPullSamples(&spu.cd_ring[write_pos * 2], chunk);
        spu.cd_ring_count += got;
    }

    // Read one stereo frame from CD ring buffer
    int cd_left = 0, cd_right = 0;
    if (spu.cd_ring_count > 0) {
        cd_left = spu.cd_ring[spu.cd_ring_read * 2];
        cd_right = spu.cd_ring[spu.cd_ring_read * 2 + 1];
        spu.cd_ring_read = (spu.cd_ring_read + 1) & CD_RING_MASK;
        spu.cd_ring_count--;
    }

    // One shared noise generator runs at the SPUCNT clock, independently
    // of voice pitch. The feedback includes the inverted bit in the SPU LFSR.
    spu.noise_timer -= 4 + ((spucnt >> 8) & 3);
    if (spu.noise_timer < 0) {
        unsigned level = spu.noise_level;
        unsigned feedback = ((level >> 15) ^ (level >> 12) ^ (level >> 11) ^
                             (level >> 10) ^ 1) &
                            1;
        spu.noise_level = (u16)((level << 1) | feedback);
        int period = 0x20000 >> ((spucnt >> 10) & 15);
        spu.noise_timer += period;
        if (spu.noise_timer < 0)
            spu.noise_timer += period;
    }

    // decode+resample, scale volume by ADSR envelope, then mix voices
    int main_left = spu.main_volume[0], main_right = spu.main_volume[1];
    spu.main_volume[0] = (short)voice_vol(rxx->main_vol.left);
    spu.main_volume[1] = (short)voice_vol(rxx->main_vol.right);
    short v1_sample = 0, v3_sample = 0, previous_sample = 0;
    for (int v = 0; v < PSYZ_SPU_NUM_VOICES; v++) {
        // Volume controls latch after the current sample, independently of
        // key-on or envelope activity. Retain their old gain for this mix.
        int left_gain = spu.voice[v].volume_current[0];
        int right_gain = spu.voice[v].volume_current[1];
        spu.voice[v].volume_current[0] =
            (short)voice_vol(rxx->voice[v].volume.left);
        spu.voice[v].volume_current[1] =
            (short)voice_vol(rxx->voice[v].volume.right);
        if (!spu.voice[v].active) {
            previous_sample = 0;
            if (spu.voice[v].key_on_pending)
                spu_key_on_voice(v);
            continue;
        }
        // AKAO changes attack/release on voices that are already playing.
        // ADSR registers remain live after key-on, like pitch and volume.
        spu.voice[v].adsr_lo = rxx->voice[v].adsr[0];
        spu.voice[v].adsr_hi = rxx->voice[v].adsr[1];
        unsigned pitch = rxx->voice[v].pitch;
        unsigned word = (unsigned)v >> 4;
        unsigned bit = 1u << (v & 15);
        if (v && (rxx->chan_fm[word] & bit)) {
            // FM uses the preceding voice after ADSR, before stereo volume.
            int modulated = ((short)pitch * (previous_sample + 32768)) >> 15;
            pitch = (u16)modulated;
        }
        if (pitch > 0x3FFF)
            pitch = 0x3FFF;
        if (spu.voice[v].delay_ticks) {
            spu.voice[v].delay_ticks--;
            rxx->voice[v].volumex = 0;
            previous_sample = 0;
            if (spu.voice[v].key_on_pending)
                spu_key_on_voice(v);
            continue;
        }
        spu.voice[v].noise_mode = (rxx->noise_mode[word] & bit) != 0;
        short s = spu_voice_step(&spu.voice[v], pitch, spu.ram);
        if (rxx->noise_mode[word] & bit)
            s = (short)spu.noise_level;
        if (spu.voice[v].env_state == ADSR_OFF) {
            s = 0;
        }
        s = (short)(((int)s * spu.voice[v].env_vol) >> 15);
        // ENVX advances after this sample has been scaled. It is readable
        // immediately, and supplies the gain of the next output sample.
        spu_voice_envelope_step(&spu.voice[v]);
        rxx->voice[v].volumex = (unsigned short)spu.voice[v].env_vol;
        previous_sample = s;
        if (v == 1) {
            v1_sample = s;
        } else if (v == 3) {
            v3_sample = s;
        }
        {
            int voice_left = (s * left_gain) >> 15;
            int voice_right = (s * right_gain) >> 15;
            left_sum += voice_left;
            right_sum += voice_right;
            if ((v < 16 && (rxx->rev_mode[0] & (1u << v))) ||
                (v >= 16 && (rxx->rev_mode[1] & (1u << (v - 16))))) {
                reverb_input_left += voice_left;
                reverb_input_right += voice_right;
            }
        }
        // KON resets the decoder/envelope after this sample has fed the
        // mixer and the next voice's FM input, as on the SPU pipeline.
        if (spu.voice[v].key_on_pending)
            spu_key_on_voice(v);
    }

    // Mute all voices. CD audio is mixed after, and not affected by mute.
    if (!(spucnt & SPU_CTRL_MASK_MUTE_SPU)) {
        left_sum = right_sum = 0;
        reverb_input_left = reverb_input_right = 0;
    }

    reverb_tick(
        clamp16(reverb_input_left), clamp16(reverb_input_right), reverb_output);
    left_sum += reverb_mul(reverb_output[0], rxx->rev_vol.left);
    right_sum += reverb_mul(reverb_output[1], rxx->rev_vol.right);

    // Mix CD audio per SPUCNT and cd_vol registers.
    if (spucnt & SPU_CTRL_MASK_CD_AUDIO_ENABLE) {
        left_sum += (cd_left * rxx->cd_vol.left) >> 15;
        right_sum += (cd_right * rxx->cd_vol.right) >> 15;
    }

    // The SPU saturates the mixed bus before applying signed master volume.
    // This also bounds the product when many loud voices overlap.
    out[0] = (short)((clamp16(left_sum) * main_left) >> 15);
    out[1] = (short)((clamp16(right_sum) * main_right) >> 15);

    // Capture buffers back to SPU RAM, as per real hardware
    write_capture(0, (short)cd_left);
    write_capture(1, (short)cd_right);
    write_capture(2, v1_sample);
    write_capture(3, v3_sample);

    // SPUSTAT bit 11 flips when capture_pos crosses 0x200
    unsigned prev_pos = spu.capture_pos;
    spu.capture_pos = (prev_pos + 2) & 0x3FF;
    if ((prev_pos ^ spu.capture_pos) & 0x200) {
        rxx->spustat ^= 1u << 11;
    }
}

void Psyz_SpuFlushCdSamples(void) {
    Psyz_AudioLock();
    spu.cd_ring_read = spu.cd_ring_count = 0;
    Psyz_AudioUnlock();
}

void Psyz_SpuPullSamples(short* out, int num_frames) {
    Psyz_AudioLock();
    if (!spu.initialized) {
        memset(out, 0, num_frames * 2 * sizeof(short));
    } else {
        for (int i = 0; i < num_frames; i++) {
            spu_tick(&out[i * 2]);
        }
    }
    Psyz_AudioUnlock();
}

#if PE_NATIVE_STATE_CPU_COMPONENTS
#include "psyz/state_audio.h"
#include <stdint.h>
static void state_spu_put(unsigned char* o, uint32_t v) {
    for (unsigned j = 0; j < 4; j++)
        o[j] = (unsigned char)(v >> (j * 8));
}
static uint32_t state_spu_get(const unsigned char* i) {
    return (uint32_t)i[0] | (uint32_t)i[1] << 8 | (uint32_t)i[2] << 16 |
           (uint32_t)i[3] << 24;
}
size_t Psyz_StateSpuBytes(void) { return 564340; }
int Psyz_StateSpuCapture(unsigned char* out, size_t bytes) {
    if (!out || bytes != 564340 || !Psyz_StateAudioOwned() || !_spu_RXX)
        return 0;
    memcpy(out, "PESPU001", 8);
    memcpy(out + 8, spu.ram, PSYZ_SPU_RAM_SIZE);
    size_t at = 8 + PSYZ_SPU_RAM_SIZE;
    state_spu_put(out + at, (uint32_t)spu.transfer_addr);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.capture_pos);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_cur);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_phase);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.noise_timer);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.noise_level);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.cd_ring_read);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.cd_ring_count);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.initialized);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_input[0][0]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_output[0][0]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_input[0][1]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_output[0][1]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_input[0][2]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_output[0][2]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_input[0][3]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_output[0][3]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_input[0][4]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_output[0][4]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_input[0][5]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_output[0][5]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_input[0][6]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_output[0][6]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_input[0][7]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_output[0][7]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_input[0][8]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_output[0][8]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_input[0][9]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_output[0][9]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_input[0][10]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_output[0][10]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_input[0][11]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_output[0][11]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_input[0][12]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_output[0][12]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_input[0][13]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_output[0][13]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_input[0][14]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_output[0][14]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_input[0][15]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_output[0][15]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_input[0][16]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_output[0][16]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_input[0][17]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_output[0][17]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_input[0][18]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_output[0][18]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_input[0][19]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_output[0][19]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_input[0][20]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_output[0][20]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_input[0][21]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_output[0][21]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_input[0][22]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_output[0][22]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_input[0][23]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_output[0][23]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_input[0][24]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_output[0][24]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_input[0][25]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_output[0][25]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_input[0][26]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_output[0][26]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_input[0][27]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_output[0][27]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_input[0][28]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_output[0][28]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_input[0][29]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_output[0][29]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_input[0][30]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_output[0][30]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_input[0][31]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_output[0][31]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_input[0][32]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_output[0][32]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_input[0][33]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_output[0][33]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_input[0][34]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_output[0][34]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_input[0][35]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_output[0][35]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_input[0][36]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_output[0][36]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_input[0][37]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_output[0][37]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_input[0][38]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_output[0][38]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_input[0][39]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_output[0][39]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_input[0][40]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_output[0][40]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_input[0][41]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_output[0][41]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_input[0][42]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_output[0][42]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_input[0][43]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_output[0][43]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_input[0][44]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_output[0][44]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_input[0][45]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_output[0][45]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_input[0][46]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_output[0][46]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_input[0][47]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_output[0][47]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_input[0][48]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_output[0][48]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_input[0][49]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_output[0][49]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_input[0][50]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_output[0][50]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_input[0][51]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_output[0][51]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_input[0][52]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_output[0][52]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_input[0][53]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_output[0][53]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_input[0][54]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_output[0][54]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_input[0][55]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_output[0][55]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_input[0][56]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_output[0][56]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_input[0][57]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_output[0][57]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_input[0][58]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_output[0][58]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_input[0][59]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_output[0][59]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_input[0][60]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_output[0][60]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_input[0][61]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_output[0][61]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_input[0][62]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_output[0][62]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_input[0][63]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_output[0][63]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_input[1][0]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_output[1][0]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_input[1][1]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_output[1][1]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_input[1][2]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_output[1][2]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_input[1][3]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_output[1][3]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_input[1][4]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_output[1][4]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_input[1][5]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_output[1][5]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_input[1][6]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_output[1][6]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_input[1][7]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_output[1][7]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_input[1][8]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_output[1][8]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_input[1][9]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_output[1][9]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_input[1][10]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_output[1][10]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_input[1][11]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_output[1][11]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_input[1][12]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_output[1][12]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_input[1][13]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_output[1][13]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_input[1][14]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_output[1][14]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_input[1][15]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_output[1][15]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_input[1][16]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_output[1][16]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_input[1][17]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_output[1][17]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_input[1][18]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_output[1][18]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_input[1][19]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_output[1][19]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_input[1][20]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_output[1][20]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_input[1][21]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_output[1][21]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_input[1][22]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_output[1][22]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_input[1][23]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_output[1][23]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_input[1][24]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_output[1][24]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_input[1][25]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_output[1][25]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_input[1][26]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_output[1][26]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_input[1][27]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_output[1][27]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_input[1][28]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_output[1][28]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_input[1][29]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_output[1][29]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_input[1][30]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_output[1][30]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_input[1][31]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_output[1][31]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_input[1][32]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_output[1][32]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_input[1][33]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_output[1][33]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_input[1][34]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_output[1][34]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_input[1][35]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_output[1][35]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_input[1][36]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_output[1][36]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_input[1][37]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_output[1][37]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_input[1][38]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_output[1][38]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_input[1][39]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_output[1][39]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_input[1][40]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_output[1][40]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_input[1][41]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_output[1][41]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_input[1][42]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_output[1][42]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_input[1][43]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_output[1][43]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_input[1][44]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_output[1][44]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_input[1][45]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_output[1][45]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_input[1][46]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_output[1][46]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_input[1][47]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_output[1][47]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_input[1][48]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_output[1][48]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_input[1][49]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_output[1][49]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_input[1][50]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_output[1][50]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_input[1][51]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_output[1][51]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_input[1][52]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_output[1][52]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_input[1][53]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_output[1][53]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_input[1][54]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_output[1][54]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_input[1][55]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_output[1][55]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_input[1][56]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_output[1][56]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_input[1][57]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_output[1][57]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_input[1][58]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_output[1][58]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_input[1][59]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_output[1][59]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_input[1][60]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_output[1][60]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_input[1][61]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_output[1][61]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_input[1][62]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_output[1][62]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_input[1][63]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.reverb_output[1][63]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[0].cur_addr);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[0].repeat_addr);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[0].hist1);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[0].hist2);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[0].block_flags);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[0].sample_idx);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[0].spos);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[0].sinc);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[0].gpos);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[0].active);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[0].key_on_pending);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[0].needs_decode);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[0].noise_mode);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[0].env_vol);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[0].env_counter);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[0].env_state);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[0].key_off);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[0].delay_ticks);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[0].adsr_lo);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[0].adsr_hi);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[0].samples[0]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[0].samples[1]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[0].samples[2]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[0].samples[3]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[0].samples[4]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[0].samples[5]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[0].samples[6]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[0].samples[7]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[0].samples[8]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[0].samples[9]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[0].samples[10]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[0].samples[11]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[0].samples[12]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[0].samples[13]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[0].samples[14]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[0].samples[15]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[0].samples[16]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[0].samples[17]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[0].samples[18]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[0].samples[19]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[0].samples[20]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[0].samples[21]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[0].samples[22]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[0].samples[23]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[0].samples[24]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[0].samples[25]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[0].samples[26]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[0].samples[27]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[0].gwin[0]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[0].gwin[1]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[0].gwin[2]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[0].gwin[3]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[0].volume_current[0]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[0].volume_current[1]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[1].cur_addr);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[1].repeat_addr);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[1].hist1);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[1].hist2);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[1].block_flags);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[1].sample_idx);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[1].spos);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[1].sinc);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[1].gpos);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[1].active);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[1].key_on_pending);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[1].needs_decode);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[1].noise_mode);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[1].env_vol);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[1].env_counter);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[1].env_state);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[1].key_off);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[1].delay_ticks);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[1].adsr_lo);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[1].adsr_hi);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[1].samples[0]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[1].samples[1]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[1].samples[2]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[1].samples[3]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[1].samples[4]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[1].samples[5]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[1].samples[6]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[1].samples[7]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[1].samples[8]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[1].samples[9]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[1].samples[10]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[1].samples[11]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[1].samples[12]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[1].samples[13]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[1].samples[14]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[1].samples[15]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[1].samples[16]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[1].samples[17]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[1].samples[18]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[1].samples[19]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[1].samples[20]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[1].samples[21]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[1].samples[22]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[1].samples[23]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[1].samples[24]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[1].samples[25]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[1].samples[26]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[1].samples[27]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[1].gwin[0]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[1].gwin[1]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[1].gwin[2]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[1].gwin[3]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[1].volume_current[0]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[1].volume_current[1]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[2].cur_addr);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[2].repeat_addr);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[2].hist1);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[2].hist2);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[2].block_flags);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[2].sample_idx);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[2].spos);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[2].sinc);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[2].gpos);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[2].active);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[2].key_on_pending);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[2].needs_decode);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[2].noise_mode);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[2].env_vol);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[2].env_counter);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[2].env_state);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[2].key_off);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[2].delay_ticks);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[2].adsr_lo);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[2].adsr_hi);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[2].samples[0]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[2].samples[1]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[2].samples[2]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[2].samples[3]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[2].samples[4]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[2].samples[5]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[2].samples[6]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[2].samples[7]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[2].samples[8]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[2].samples[9]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[2].samples[10]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[2].samples[11]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[2].samples[12]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[2].samples[13]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[2].samples[14]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[2].samples[15]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[2].samples[16]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[2].samples[17]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[2].samples[18]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[2].samples[19]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[2].samples[20]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[2].samples[21]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[2].samples[22]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[2].samples[23]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[2].samples[24]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[2].samples[25]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[2].samples[26]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[2].samples[27]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[2].gwin[0]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[2].gwin[1]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[2].gwin[2]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[2].gwin[3]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[2].volume_current[0]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[2].volume_current[1]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[3].cur_addr);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[3].repeat_addr);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[3].hist1);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[3].hist2);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[3].block_flags);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[3].sample_idx);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[3].spos);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[3].sinc);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[3].gpos);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[3].active);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[3].key_on_pending);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[3].needs_decode);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[3].noise_mode);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[3].env_vol);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[3].env_counter);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[3].env_state);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[3].key_off);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[3].delay_ticks);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[3].adsr_lo);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[3].adsr_hi);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[3].samples[0]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[3].samples[1]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[3].samples[2]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[3].samples[3]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[3].samples[4]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[3].samples[5]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[3].samples[6]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[3].samples[7]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[3].samples[8]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[3].samples[9]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[3].samples[10]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[3].samples[11]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[3].samples[12]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[3].samples[13]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[3].samples[14]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[3].samples[15]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[3].samples[16]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[3].samples[17]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[3].samples[18]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[3].samples[19]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[3].samples[20]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[3].samples[21]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[3].samples[22]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[3].samples[23]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[3].samples[24]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[3].samples[25]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[3].samples[26]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[3].samples[27]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[3].gwin[0]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[3].gwin[1]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[3].gwin[2]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[3].gwin[3]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[3].volume_current[0]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[3].volume_current[1]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[4].cur_addr);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[4].repeat_addr);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[4].hist1);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[4].hist2);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[4].block_flags);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[4].sample_idx);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[4].spos);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[4].sinc);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[4].gpos);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[4].active);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[4].key_on_pending);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[4].needs_decode);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[4].noise_mode);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[4].env_vol);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[4].env_counter);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[4].env_state);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[4].key_off);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[4].delay_ticks);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[4].adsr_lo);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[4].adsr_hi);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[4].samples[0]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[4].samples[1]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[4].samples[2]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[4].samples[3]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[4].samples[4]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[4].samples[5]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[4].samples[6]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[4].samples[7]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[4].samples[8]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[4].samples[9]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[4].samples[10]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[4].samples[11]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[4].samples[12]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[4].samples[13]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[4].samples[14]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[4].samples[15]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[4].samples[16]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[4].samples[17]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[4].samples[18]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[4].samples[19]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[4].samples[20]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[4].samples[21]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[4].samples[22]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[4].samples[23]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[4].samples[24]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[4].samples[25]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[4].samples[26]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[4].samples[27]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[4].gwin[0]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[4].gwin[1]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[4].gwin[2]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[4].gwin[3]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[4].volume_current[0]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[4].volume_current[1]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[5].cur_addr);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[5].repeat_addr);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[5].hist1);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[5].hist2);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[5].block_flags);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[5].sample_idx);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[5].spos);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[5].sinc);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[5].gpos);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[5].active);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[5].key_on_pending);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[5].needs_decode);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[5].noise_mode);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[5].env_vol);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[5].env_counter);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[5].env_state);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[5].key_off);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[5].delay_ticks);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[5].adsr_lo);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[5].adsr_hi);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[5].samples[0]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[5].samples[1]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[5].samples[2]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[5].samples[3]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[5].samples[4]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[5].samples[5]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[5].samples[6]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[5].samples[7]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[5].samples[8]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[5].samples[9]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[5].samples[10]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[5].samples[11]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[5].samples[12]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[5].samples[13]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[5].samples[14]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[5].samples[15]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[5].samples[16]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[5].samples[17]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[5].samples[18]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[5].samples[19]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[5].samples[20]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[5].samples[21]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[5].samples[22]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[5].samples[23]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[5].samples[24]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[5].samples[25]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[5].samples[26]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[5].samples[27]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[5].gwin[0]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[5].gwin[1]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[5].gwin[2]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[5].gwin[3]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[5].volume_current[0]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[5].volume_current[1]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[6].cur_addr);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[6].repeat_addr);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[6].hist1);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[6].hist2);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[6].block_flags);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[6].sample_idx);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[6].spos);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[6].sinc);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[6].gpos);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[6].active);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[6].key_on_pending);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[6].needs_decode);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[6].noise_mode);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[6].env_vol);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[6].env_counter);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[6].env_state);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[6].key_off);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[6].delay_ticks);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[6].adsr_lo);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[6].adsr_hi);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[6].samples[0]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[6].samples[1]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[6].samples[2]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[6].samples[3]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[6].samples[4]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[6].samples[5]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[6].samples[6]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[6].samples[7]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[6].samples[8]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[6].samples[9]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[6].samples[10]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[6].samples[11]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[6].samples[12]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[6].samples[13]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[6].samples[14]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[6].samples[15]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[6].samples[16]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[6].samples[17]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[6].samples[18]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[6].samples[19]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[6].samples[20]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[6].samples[21]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[6].samples[22]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[6].samples[23]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[6].samples[24]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[6].samples[25]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[6].samples[26]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[6].samples[27]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[6].gwin[0]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[6].gwin[1]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[6].gwin[2]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[6].gwin[3]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[6].volume_current[0]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[6].volume_current[1]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[7].cur_addr);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[7].repeat_addr);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[7].hist1);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[7].hist2);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[7].block_flags);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[7].sample_idx);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[7].spos);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[7].sinc);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[7].gpos);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[7].active);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[7].key_on_pending);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[7].needs_decode);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[7].noise_mode);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[7].env_vol);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[7].env_counter);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[7].env_state);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[7].key_off);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[7].delay_ticks);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[7].adsr_lo);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[7].adsr_hi);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[7].samples[0]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[7].samples[1]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[7].samples[2]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[7].samples[3]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[7].samples[4]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[7].samples[5]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[7].samples[6]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[7].samples[7]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[7].samples[8]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[7].samples[9]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[7].samples[10]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[7].samples[11]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[7].samples[12]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[7].samples[13]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[7].samples[14]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[7].samples[15]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[7].samples[16]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[7].samples[17]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[7].samples[18]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[7].samples[19]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[7].samples[20]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[7].samples[21]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[7].samples[22]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[7].samples[23]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[7].samples[24]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[7].samples[25]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[7].samples[26]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[7].samples[27]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[7].gwin[0]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[7].gwin[1]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[7].gwin[2]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[7].gwin[3]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[7].volume_current[0]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[7].volume_current[1]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[8].cur_addr);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[8].repeat_addr);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[8].hist1);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[8].hist2);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[8].block_flags);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[8].sample_idx);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[8].spos);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[8].sinc);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[8].gpos);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[8].active);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[8].key_on_pending);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[8].needs_decode);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[8].noise_mode);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[8].env_vol);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[8].env_counter);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[8].env_state);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[8].key_off);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[8].delay_ticks);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[8].adsr_lo);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[8].adsr_hi);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[8].samples[0]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[8].samples[1]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[8].samples[2]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[8].samples[3]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[8].samples[4]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[8].samples[5]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[8].samples[6]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[8].samples[7]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[8].samples[8]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[8].samples[9]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[8].samples[10]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[8].samples[11]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[8].samples[12]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[8].samples[13]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[8].samples[14]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[8].samples[15]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[8].samples[16]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[8].samples[17]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[8].samples[18]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[8].samples[19]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[8].samples[20]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[8].samples[21]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[8].samples[22]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[8].samples[23]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[8].samples[24]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[8].samples[25]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[8].samples[26]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[8].samples[27]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[8].gwin[0]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[8].gwin[1]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[8].gwin[2]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[8].gwin[3]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[8].volume_current[0]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[8].volume_current[1]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[9].cur_addr);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[9].repeat_addr);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[9].hist1);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[9].hist2);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[9].block_flags);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[9].sample_idx);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[9].spos);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[9].sinc);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[9].gpos);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[9].active);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[9].key_on_pending);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[9].needs_decode);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[9].noise_mode);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[9].env_vol);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[9].env_counter);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[9].env_state);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[9].key_off);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[9].delay_ticks);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[9].adsr_lo);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[9].adsr_hi);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[9].samples[0]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[9].samples[1]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[9].samples[2]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[9].samples[3]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[9].samples[4]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[9].samples[5]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[9].samples[6]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[9].samples[7]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[9].samples[8]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[9].samples[9]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[9].samples[10]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[9].samples[11]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[9].samples[12]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[9].samples[13]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[9].samples[14]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[9].samples[15]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[9].samples[16]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[9].samples[17]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[9].samples[18]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[9].samples[19]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[9].samples[20]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[9].samples[21]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[9].samples[22]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[9].samples[23]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[9].samples[24]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[9].samples[25]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[9].samples[26]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[9].samples[27]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[9].gwin[0]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[9].gwin[1]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[9].gwin[2]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[9].gwin[3]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[9].volume_current[0]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[9].volume_current[1]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[10].cur_addr);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[10].repeat_addr);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[10].hist1);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[10].hist2);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[10].block_flags);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[10].sample_idx);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[10].spos);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[10].sinc);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[10].gpos);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[10].active);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[10].key_on_pending);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[10].needs_decode);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[10].noise_mode);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[10].env_vol);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[10].env_counter);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[10].env_state);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[10].key_off);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[10].delay_ticks);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[10].adsr_lo);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[10].adsr_hi);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[10].samples[0]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[10].samples[1]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[10].samples[2]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[10].samples[3]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[10].samples[4]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[10].samples[5]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[10].samples[6]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[10].samples[7]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[10].samples[8]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[10].samples[9]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[10].samples[10]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[10].samples[11]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[10].samples[12]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[10].samples[13]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[10].samples[14]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[10].samples[15]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[10].samples[16]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[10].samples[17]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[10].samples[18]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[10].samples[19]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[10].samples[20]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[10].samples[21]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[10].samples[22]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[10].samples[23]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[10].samples[24]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[10].samples[25]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[10].samples[26]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[10].samples[27]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[10].gwin[0]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[10].gwin[1]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[10].gwin[2]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[10].gwin[3]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[10].volume_current[0]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[10].volume_current[1]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[11].cur_addr);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[11].repeat_addr);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[11].hist1);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[11].hist2);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[11].block_flags);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[11].sample_idx);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[11].spos);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[11].sinc);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[11].gpos);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[11].active);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[11].key_on_pending);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[11].needs_decode);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[11].noise_mode);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[11].env_vol);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[11].env_counter);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[11].env_state);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[11].key_off);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[11].delay_ticks);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[11].adsr_lo);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[11].adsr_hi);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[11].samples[0]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[11].samples[1]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[11].samples[2]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[11].samples[3]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[11].samples[4]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[11].samples[5]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[11].samples[6]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[11].samples[7]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[11].samples[8]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[11].samples[9]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[11].samples[10]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[11].samples[11]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[11].samples[12]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[11].samples[13]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[11].samples[14]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[11].samples[15]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[11].samples[16]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[11].samples[17]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[11].samples[18]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[11].samples[19]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[11].samples[20]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[11].samples[21]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[11].samples[22]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[11].samples[23]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[11].samples[24]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[11].samples[25]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[11].samples[26]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[11].samples[27]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[11].gwin[0]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[11].gwin[1]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[11].gwin[2]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[11].gwin[3]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[11].volume_current[0]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[11].volume_current[1]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[12].cur_addr);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[12].repeat_addr);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[12].hist1);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[12].hist2);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[12].block_flags);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[12].sample_idx);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[12].spos);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[12].sinc);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[12].gpos);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[12].active);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[12].key_on_pending);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[12].needs_decode);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[12].noise_mode);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[12].env_vol);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[12].env_counter);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[12].env_state);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[12].key_off);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[12].delay_ticks);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[12].adsr_lo);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[12].adsr_hi);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[12].samples[0]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[12].samples[1]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[12].samples[2]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[12].samples[3]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[12].samples[4]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[12].samples[5]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[12].samples[6]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[12].samples[7]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[12].samples[8]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[12].samples[9]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[12].samples[10]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[12].samples[11]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[12].samples[12]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[12].samples[13]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[12].samples[14]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[12].samples[15]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[12].samples[16]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[12].samples[17]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[12].samples[18]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[12].samples[19]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[12].samples[20]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[12].samples[21]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[12].samples[22]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[12].samples[23]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[12].samples[24]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[12].samples[25]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[12].samples[26]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[12].samples[27]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[12].gwin[0]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[12].gwin[1]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[12].gwin[2]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[12].gwin[3]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[12].volume_current[0]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[12].volume_current[1]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[13].cur_addr);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[13].repeat_addr);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[13].hist1);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[13].hist2);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[13].block_flags);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[13].sample_idx);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[13].spos);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[13].sinc);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[13].gpos);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[13].active);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[13].key_on_pending);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[13].needs_decode);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[13].noise_mode);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[13].env_vol);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[13].env_counter);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[13].env_state);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[13].key_off);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[13].delay_ticks);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[13].adsr_lo);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[13].adsr_hi);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[13].samples[0]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[13].samples[1]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[13].samples[2]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[13].samples[3]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[13].samples[4]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[13].samples[5]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[13].samples[6]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[13].samples[7]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[13].samples[8]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[13].samples[9]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[13].samples[10]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[13].samples[11]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[13].samples[12]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[13].samples[13]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[13].samples[14]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[13].samples[15]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[13].samples[16]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[13].samples[17]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[13].samples[18]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[13].samples[19]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[13].samples[20]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[13].samples[21]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[13].samples[22]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[13].samples[23]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[13].samples[24]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[13].samples[25]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[13].samples[26]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[13].samples[27]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[13].gwin[0]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[13].gwin[1]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[13].gwin[2]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[13].gwin[3]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[13].volume_current[0]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[13].volume_current[1]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[14].cur_addr);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[14].repeat_addr);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[14].hist1);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[14].hist2);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[14].block_flags);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[14].sample_idx);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[14].spos);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[14].sinc);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[14].gpos);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[14].active);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[14].key_on_pending);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[14].needs_decode);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[14].noise_mode);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[14].env_vol);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[14].env_counter);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[14].env_state);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[14].key_off);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[14].delay_ticks);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[14].adsr_lo);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[14].adsr_hi);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[14].samples[0]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[14].samples[1]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[14].samples[2]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[14].samples[3]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[14].samples[4]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[14].samples[5]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[14].samples[6]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[14].samples[7]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[14].samples[8]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[14].samples[9]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[14].samples[10]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[14].samples[11]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[14].samples[12]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[14].samples[13]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[14].samples[14]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[14].samples[15]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[14].samples[16]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[14].samples[17]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[14].samples[18]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[14].samples[19]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[14].samples[20]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[14].samples[21]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[14].samples[22]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[14].samples[23]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[14].samples[24]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[14].samples[25]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[14].samples[26]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[14].samples[27]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[14].gwin[0]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[14].gwin[1]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[14].gwin[2]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[14].gwin[3]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[14].volume_current[0]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[14].volume_current[1]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[15].cur_addr);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[15].repeat_addr);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[15].hist1);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[15].hist2);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[15].block_flags);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[15].sample_idx);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[15].spos);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[15].sinc);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[15].gpos);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[15].active);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[15].key_on_pending);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[15].needs_decode);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[15].noise_mode);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[15].env_vol);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[15].env_counter);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[15].env_state);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[15].key_off);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[15].delay_ticks);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[15].adsr_lo);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[15].adsr_hi);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[15].samples[0]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[15].samples[1]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[15].samples[2]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[15].samples[3]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[15].samples[4]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[15].samples[5]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[15].samples[6]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[15].samples[7]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[15].samples[8]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[15].samples[9]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[15].samples[10]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[15].samples[11]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[15].samples[12]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[15].samples[13]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[15].samples[14]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[15].samples[15]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[15].samples[16]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[15].samples[17]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[15].samples[18]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[15].samples[19]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[15].samples[20]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[15].samples[21]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[15].samples[22]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[15].samples[23]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[15].samples[24]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[15].samples[25]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[15].samples[26]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[15].samples[27]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[15].gwin[0]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[15].gwin[1]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[15].gwin[2]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[15].gwin[3]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[15].volume_current[0]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[15].volume_current[1]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[16].cur_addr);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[16].repeat_addr);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[16].hist1);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[16].hist2);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[16].block_flags);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[16].sample_idx);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[16].spos);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[16].sinc);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[16].gpos);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[16].active);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[16].key_on_pending);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[16].needs_decode);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[16].noise_mode);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[16].env_vol);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[16].env_counter);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[16].env_state);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[16].key_off);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[16].delay_ticks);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[16].adsr_lo);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[16].adsr_hi);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[16].samples[0]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[16].samples[1]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[16].samples[2]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[16].samples[3]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[16].samples[4]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[16].samples[5]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[16].samples[6]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[16].samples[7]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[16].samples[8]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[16].samples[9]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[16].samples[10]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[16].samples[11]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[16].samples[12]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[16].samples[13]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[16].samples[14]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[16].samples[15]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[16].samples[16]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[16].samples[17]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[16].samples[18]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[16].samples[19]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[16].samples[20]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[16].samples[21]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[16].samples[22]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[16].samples[23]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[16].samples[24]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[16].samples[25]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[16].samples[26]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[16].samples[27]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[16].gwin[0]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[16].gwin[1]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[16].gwin[2]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[16].gwin[3]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[16].volume_current[0]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[16].volume_current[1]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[17].cur_addr);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[17].repeat_addr);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[17].hist1);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[17].hist2);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[17].block_flags);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[17].sample_idx);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[17].spos);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[17].sinc);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[17].gpos);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[17].active);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[17].key_on_pending);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[17].needs_decode);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[17].noise_mode);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[17].env_vol);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[17].env_counter);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[17].env_state);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[17].key_off);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[17].delay_ticks);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[17].adsr_lo);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[17].adsr_hi);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[17].samples[0]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[17].samples[1]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[17].samples[2]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[17].samples[3]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[17].samples[4]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[17].samples[5]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[17].samples[6]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[17].samples[7]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[17].samples[8]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[17].samples[9]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[17].samples[10]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[17].samples[11]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[17].samples[12]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[17].samples[13]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[17].samples[14]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[17].samples[15]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[17].samples[16]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[17].samples[17]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[17].samples[18]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[17].samples[19]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[17].samples[20]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[17].samples[21]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[17].samples[22]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[17].samples[23]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[17].samples[24]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[17].samples[25]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[17].samples[26]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[17].samples[27]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[17].gwin[0]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[17].gwin[1]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[17].gwin[2]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[17].gwin[3]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[17].volume_current[0]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[17].volume_current[1]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[18].cur_addr);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[18].repeat_addr);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[18].hist1);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[18].hist2);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[18].block_flags);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[18].sample_idx);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[18].spos);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[18].sinc);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[18].gpos);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[18].active);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[18].key_on_pending);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[18].needs_decode);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[18].noise_mode);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[18].env_vol);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[18].env_counter);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[18].env_state);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[18].key_off);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[18].delay_ticks);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[18].adsr_lo);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[18].adsr_hi);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[18].samples[0]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[18].samples[1]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[18].samples[2]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[18].samples[3]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[18].samples[4]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[18].samples[5]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[18].samples[6]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[18].samples[7]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[18].samples[8]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[18].samples[9]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[18].samples[10]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[18].samples[11]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[18].samples[12]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[18].samples[13]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[18].samples[14]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[18].samples[15]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[18].samples[16]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[18].samples[17]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[18].samples[18]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[18].samples[19]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[18].samples[20]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[18].samples[21]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[18].samples[22]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[18].samples[23]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[18].samples[24]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[18].samples[25]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[18].samples[26]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[18].samples[27]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[18].gwin[0]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[18].gwin[1]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[18].gwin[2]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[18].gwin[3]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[18].volume_current[0]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[18].volume_current[1]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[19].cur_addr);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[19].repeat_addr);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[19].hist1);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[19].hist2);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[19].block_flags);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[19].sample_idx);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[19].spos);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[19].sinc);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[19].gpos);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[19].active);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[19].key_on_pending);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[19].needs_decode);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[19].noise_mode);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[19].env_vol);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[19].env_counter);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[19].env_state);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[19].key_off);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[19].delay_ticks);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[19].adsr_lo);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[19].adsr_hi);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[19].samples[0]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[19].samples[1]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[19].samples[2]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[19].samples[3]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[19].samples[4]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[19].samples[5]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[19].samples[6]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[19].samples[7]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[19].samples[8]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[19].samples[9]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[19].samples[10]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[19].samples[11]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[19].samples[12]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[19].samples[13]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[19].samples[14]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[19].samples[15]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[19].samples[16]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[19].samples[17]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[19].samples[18]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[19].samples[19]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[19].samples[20]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[19].samples[21]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[19].samples[22]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[19].samples[23]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[19].samples[24]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[19].samples[25]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[19].samples[26]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[19].samples[27]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[19].gwin[0]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[19].gwin[1]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[19].gwin[2]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[19].gwin[3]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[19].volume_current[0]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[19].volume_current[1]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[20].cur_addr);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[20].repeat_addr);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[20].hist1);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[20].hist2);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[20].block_flags);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[20].sample_idx);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[20].spos);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[20].sinc);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[20].gpos);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[20].active);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[20].key_on_pending);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[20].needs_decode);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[20].noise_mode);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[20].env_vol);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[20].env_counter);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[20].env_state);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[20].key_off);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[20].delay_ticks);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[20].adsr_lo);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[20].adsr_hi);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[20].samples[0]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[20].samples[1]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[20].samples[2]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[20].samples[3]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[20].samples[4]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[20].samples[5]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[20].samples[6]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[20].samples[7]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[20].samples[8]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[20].samples[9]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[20].samples[10]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[20].samples[11]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[20].samples[12]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[20].samples[13]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[20].samples[14]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[20].samples[15]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[20].samples[16]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[20].samples[17]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[20].samples[18]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[20].samples[19]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[20].samples[20]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[20].samples[21]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[20].samples[22]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[20].samples[23]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[20].samples[24]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[20].samples[25]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[20].samples[26]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[20].samples[27]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[20].gwin[0]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[20].gwin[1]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[20].gwin[2]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[20].gwin[3]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[20].volume_current[0]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[20].volume_current[1]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[21].cur_addr);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[21].repeat_addr);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[21].hist1);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[21].hist2);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[21].block_flags);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[21].sample_idx);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[21].spos);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[21].sinc);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[21].gpos);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[21].active);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[21].key_on_pending);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[21].needs_decode);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[21].noise_mode);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[21].env_vol);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[21].env_counter);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[21].env_state);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[21].key_off);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[21].delay_ticks);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[21].adsr_lo);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[21].adsr_hi);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[21].samples[0]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[21].samples[1]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[21].samples[2]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[21].samples[3]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[21].samples[4]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[21].samples[5]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[21].samples[6]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[21].samples[7]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[21].samples[8]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[21].samples[9]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[21].samples[10]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[21].samples[11]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[21].samples[12]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[21].samples[13]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[21].samples[14]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[21].samples[15]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[21].samples[16]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[21].samples[17]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[21].samples[18]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[21].samples[19]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[21].samples[20]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[21].samples[21]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[21].samples[22]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[21].samples[23]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[21].samples[24]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[21].samples[25]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[21].samples[26]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[21].samples[27]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[21].gwin[0]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[21].gwin[1]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[21].gwin[2]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[21].gwin[3]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[21].volume_current[0]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[21].volume_current[1]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[22].cur_addr);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[22].repeat_addr);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[22].hist1);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[22].hist2);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[22].block_flags);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[22].sample_idx);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[22].spos);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[22].sinc);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[22].gpos);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[22].active);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[22].key_on_pending);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[22].needs_decode);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[22].noise_mode);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[22].env_vol);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[22].env_counter);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[22].env_state);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[22].key_off);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[22].delay_ticks);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[22].adsr_lo);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[22].adsr_hi);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[22].samples[0]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[22].samples[1]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[22].samples[2]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[22].samples[3]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[22].samples[4]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[22].samples[5]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[22].samples[6]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[22].samples[7]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[22].samples[8]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[22].samples[9]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[22].samples[10]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[22].samples[11]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[22].samples[12]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[22].samples[13]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[22].samples[14]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[22].samples[15]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[22].samples[16]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[22].samples[17]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[22].samples[18]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[22].samples[19]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[22].samples[20]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[22].samples[21]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[22].samples[22]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[22].samples[23]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[22].samples[24]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[22].samples[25]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[22].samples[26]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[22].samples[27]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[22].gwin[0]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[22].gwin[1]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[22].gwin[2]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[22].gwin[3]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[22].volume_current[0]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[22].volume_current[1]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[23].cur_addr);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[23].repeat_addr);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[23].hist1);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[23].hist2);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[23].block_flags);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[23].sample_idx);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[23].spos);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[23].sinc);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[23].gpos);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[23].active);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[23].key_on_pending);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[23].needs_decode);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[23].noise_mode);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[23].env_vol);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[23].env_counter);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[23].env_state);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[23].key_off);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[23].delay_ticks);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[23].adsr_lo);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[23].adsr_hi);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[23].samples[0]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[23].samples[1]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[23].samples[2]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[23].samples[3]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[23].samples[4]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[23].samples[5]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[23].samples[6]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[23].samples[7]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[23].samples[8]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[23].samples[9]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[23].samples[10]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[23].samples[11]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[23].samples[12]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[23].samples[13]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[23].samples[14]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[23].samples[15]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[23].samples[16]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[23].samples[17]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[23].samples[18]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[23].samples[19]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[23].samples[20]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[23].samples[21]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[23].samples[22]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[23].samples[23]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[23].samples[24]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[23].samples[25]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[23].samples[26]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[23].samples[27]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[23].gwin[0]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[23].gwin[1]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[23].gwin[2]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[23].gwin[3]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[23].volume_current[0]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.voice[23].volume_current[1]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.main_volume[0]);
    at += 4;
    state_spu_put(out + at, (uint32_t)spu.main_volume[1]);
    at += 4;
    for (unsigned i = 0; i < 8192; i++) {
        state_spu_put(out + at, (uint32_t)spu.cd_ring[i]);
        at += 4;
    }
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[0]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[1]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[2]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[3]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[4]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[5]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[6]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[7]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[8]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[9]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[10]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[11]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[12]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[13]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[14]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[15]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[16]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[17]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[18]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[19]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[20]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[21]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[22]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[23]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[24]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[25]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[26]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[27]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[28]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[29]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[30]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[31]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[32]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[33]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[34]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[35]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[36]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[37]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[38]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[39]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[40]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[41]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[42]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[43]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[44]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[45]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[46]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[47]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[48]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[49]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[50]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[51]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[52]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[53]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[54]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[55]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[56]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[57]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[58]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[59]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[60]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[61]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[62]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[63]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[64]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[65]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[66]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[67]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[68]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[69]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[70]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[71]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[72]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[73]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[74]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[75]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[76]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[77]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[78]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[79]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[80]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[81]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[82]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[83]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[84]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[85]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[86]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[87]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[88]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[89]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[90]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[91]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[92]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[93]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[94]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[95]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[96]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[97]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[98]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[99]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[100]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[101]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[102]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[103]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[104]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[105]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[106]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[107]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[108]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[109]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[110]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[111]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[112]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[113]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[114]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[115]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[116]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[117]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[118]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[119]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[120]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[121]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[122]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[123]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[124]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[125]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[126]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[127]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[128]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[129]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[130]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[131]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[132]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[133]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[134]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[135]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[136]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[137]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[138]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[139]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[140]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[141]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[142]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[143]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[144]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[145]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[146]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[147]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[148]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[149]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[150]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[151]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[152]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[153]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[154]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[155]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[156]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[157]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[158]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[159]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[160]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[161]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[162]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[163]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[164]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[165]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[166]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[167]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[168]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[169]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[170]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[171]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[172]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[173]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[174]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[175]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[176]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[177]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[178]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[179]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[180]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[181]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[182]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[183]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[184]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[185]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[186]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[187]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[188]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[189]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[190]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[191]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[192]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[193]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[194]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[195]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[196]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[197]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[198]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[199]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[200]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[201]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[202]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[203]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[204]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[205]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[206]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[207]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[208]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[209]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[210]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[211]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[212]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[213]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[214]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[215]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[216]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[217]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[218]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[219]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[220]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[221]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[222]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[223]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[224]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[225]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[226]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[227]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[228]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[229]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[230]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[231]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[232]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[233]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[234]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[235]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[236]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[237]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[238]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[239]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[240]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[241]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[242]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[243]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[244]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[245]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[246]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[247]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[248]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[249]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[250]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[251]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[252]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[253]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[254]);
    at += 4;
    state_spu_put(out + at, (uint32_t)_spu_RXX->raw[255]);
    at += 4;
    return at == bytes;
}
int Psyz_StateSpuValidate(const unsigned char* in, size_t bytes) {
    if (!in || bytes != 564340 || memcmp(in, "PESPU001", 8))
        return 0;
    size_t at = 8 + PSYZ_SPU_RAM_SIZE;
    uint32_t v;
    v = state_spu_get(in + at);
    at += 4;
    if (v >= PSYZ_SPU_RAM_SIZE)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 1023 || (v & 1))
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v >= PSYZ_SPU_RAM_SIZE)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 63)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (0)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v >= CD_RING_FRAMES)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > CD_RING_FRAMES)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 1)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v >= PSYZ_SPU_RAM_SIZE)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v >= PSYZ_SPU_RAM_SIZE)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 255)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 28)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (0)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (0)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 3)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 1)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 1)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 1)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 1)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (0)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (0)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > ADSR_OFF)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 2)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > ENV_KEYON_DELAY_TICKS)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v >= PSYZ_SPU_RAM_SIZE)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v >= PSYZ_SPU_RAM_SIZE)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 255)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 28)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (0)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (0)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 3)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 1)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 1)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 1)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 1)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (0)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (0)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > ADSR_OFF)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 2)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > ENV_KEYON_DELAY_TICKS)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v >= PSYZ_SPU_RAM_SIZE)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v >= PSYZ_SPU_RAM_SIZE)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 255)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 28)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (0)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (0)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 3)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 1)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 1)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 1)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 1)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (0)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (0)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > ADSR_OFF)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 2)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > ENV_KEYON_DELAY_TICKS)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v >= PSYZ_SPU_RAM_SIZE)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v >= PSYZ_SPU_RAM_SIZE)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 255)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 28)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (0)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (0)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 3)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 1)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 1)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 1)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 1)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (0)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (0)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > ADSR_OFF)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 2)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > ENV_KEYON_DELAY_TICKS)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v >= PSYZ_SPU_RAM_SIZE)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v >= PSYZ_SPU_RAM_SIZE)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 255)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 28)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (0)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (0)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 3)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 1)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 1)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 1)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 1)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (0)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (0)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > ADSR_OFF)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 2)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > ENV_KEYON_DELAY_TICKS)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v >= PSYZ_SPU_RAM_SIZE)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v >= PSYZ_SPU_RAM_SIZE)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 255)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 28)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (0)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (0)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 3)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 1)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 1)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 1)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 1)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (0)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (0)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > ADSR_OFF)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 2)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > ENV_KEYON_DELAY_TICKS)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v >= PSYZ_SPU_RAM_SIZE)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v >= PSYZ_SPU_RAM_SIZE)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 255)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 28)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (0)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (0)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 3)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 1)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 1)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 1)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 1)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (0)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (0)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > ADSR_OFF)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 2)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > ENV_KEYON_DELAY_TICKS)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v >= PSYZ_SPU_RAM_SIZE)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v >= PSYZ_SPU_RAM_SIZE)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 255)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 28)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (0)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (0)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 3)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 1)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 1)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 1)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 1)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (0)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (0)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > ADSR_OFF)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 2)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > ENV_KEYON_DELAY_TICKS)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v >= PSYZ_SPU_RAM_SIZE)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v >= PSYZ_SPU_RAM_SIZE)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 255)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 28)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (0)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (0)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 3)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 1)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 1)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 1)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 1)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (0)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (0)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > ADSR_OFF)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 2)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > ENV_KEYON_DELAY_TICKS)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v >= PSYZ_SPU_RAM_SIZE)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v >= PSYZ_SPU_RAM_SIZE)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 255)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 28)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (0)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (0)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 3)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 1)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 1)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 1)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 1)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (0)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (0)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > ADSR_OFF)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 2)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > ENV_KEYON_DELAY_TICKS)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v >= PSYZ_SPU_RAM_SIZE)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v >= PSYZ_SPU_RAM_SIZE)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 255)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 28)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (0)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (0)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 3)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 1)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 1)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 1)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 1)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (0)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (0)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > ADSR_OFF)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 2)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > ENV_KEYON_DELAY_TICKS)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v >= PSYZ_SPU_RAM_SIZE)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v >= PSYZ_SPU_RAM_SIZE)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 255)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 28)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (0)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (0)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 3)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 1)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 1)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 1)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 1)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (0)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (0)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > ADSR_OFF)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 2)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > ENV_KEYON_DELAY_TICKS)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v >= PSYZ_SPU_RAM_SIZE)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v >= PSYZ_SPU_RAM_SIZE)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 255)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 28)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (0)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (0)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 3)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 1)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 1)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 1)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 1)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (0)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (0)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > ADSR_OFF)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 2)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > ENV_KEYON_DELAY_TICKS)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v >= PSYZ_SPU_RAM_SIZE)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v >= PSYZ_SPU_RAM_SIZE)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 255)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 28)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (0)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (0)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 3)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 1)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 1)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 1)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 1)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (0)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (0)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > ADSR_OFF)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 2)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > ENV_KEYON_DELAY_TICKS)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v >= PSYZ_SPU_RAM_SIZE)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v >= PSYZ_SPU_RAM_SIZE)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 255)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 28)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (0)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (0)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 3)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 1)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 1)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 1)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 1)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (0)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (0)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > ADSR_OFF)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 2)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > ENV_KEYON_DELAY_TICKS)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v >= PSYZ_SPU_RAM_SIZE)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v >= PSYZ_SPU_RAM_SIZE)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 255)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 28)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (0)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (0)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 3)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 1)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 1)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 1)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 1)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (0)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (0)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > ADSR_OFF)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 2)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > ENV_KEYON_DELAY_TICKS)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v >= PSYZ_SPU_RAM_SIZE)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v >= PSYZ_SPU_RAM_SIZE)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 255)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 28)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (0)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (0)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 3)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 1)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 1)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 1)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 1)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (0)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (0)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > ADSR_OFF)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 2)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > ENV_KEYON_DELAY_TICKS)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v >= PSYZ_SPU_RAM_SIZE)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v >= PSYZ_SPU_RAM_SIZE)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 255)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 28)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (0)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (0)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 3)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 1)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 1)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 1)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 1)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (0)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (0)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > ADSR_OFF)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 2)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > ENV_KEYON_DELAY_TICKS)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v >= PSYZ_SPU_RAM_SIZE)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v >= PSYZ_SPU_RAM_SIZE)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 255)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 28)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (0)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (0)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 3)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 1)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 1)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 1)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 1)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (0)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (0)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > ADSR_OFF)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 2)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > ENV_KEYON_DELAY_TICKS)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v >= PSYZ_SPU_RAM_SIZE)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v >= PSYZ_SPU_RAM_SIZE)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 255)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 28)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (0)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (0)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 3)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 1)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 1)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 1)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 1)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (0)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (0)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > ADSR_OFF)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 2)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > ENV_KEYON_DELAY_TICKS)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v >= PSYZ_SPU_RAM_SIZE)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v >= PSYZ_SPU_RAM_SIZE)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 255)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 28)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (0)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (0)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 3)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 1)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 1)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 1)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 1)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (0)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (0)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > ADSR_OFF)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 2)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > ENV_KEYON_DELAY_TICKS)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v >= PSYZ_SPU_RAM_SIZE)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v >= PSYZ_SPU_RAM_SIZE)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 255)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 28)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (0)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (0)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 3)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 1)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 1)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 1)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 1)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (0)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (0)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > ADSR_OFF)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 2)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > ENV_KEYON_DELAY_TICKS)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v >= PSYZ_SPU_RAM_SIZE)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v >= PSYZ_SPU_RAM_SIZE)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 255)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 28)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (0)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (0)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 3)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 1)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 1)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 1)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 1)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (0)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (0)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > ADSR_OFF)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 2)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > ENV_KEYON_DELAY_TICKS)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v >= PSYZ_SPU_RAM_SIZE)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v >= PSYZ_SPU_RAM_SIZE)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 255)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 28)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (0)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (0)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 3)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 1)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 1)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 1)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 1)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (0)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (0)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > ADSR_OFF)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 2)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > ENV_KEYON_DELAY_TICKS)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    for (unsigned i = 0; i < 8192; i++) {
        v = state_spu_get(in + at);
        at += 4;
        if ((int32_t)v < -32768 || (int32_t)v > 32767)
            return 0;
    }
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if ((int32_t)v < -32768 || (int32_t)v > 32767)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    v = state_spu_get(in + at);
    at += 4;
    if (v > 65535)
        return 0;
    (void)v;
    return at == bytes;
}
int Psyz_StateSpuRestore(const unsigned char* in, size_t bytes) {
    if (!Psyz_StateAudioOwned() || !_spu_RXX ||
        !Psyz_StateSpuValidate(in, bytes))
        return 0;
    if (!Psyz_StateAudioDiscardQueued())
        return 0;
    memcpy(spu.ram, in + 8, PSYZ_SPU_RAM_SIZE);
    size_t at = 8 + PSYZ_SPU_RAM_SIZE;
    spu.transfer_addr = (__typeof__(spu.transfer_addr))state_spu_get(in + at);
    at += 4;
    spu.capture_pos = (__typeof__(spu.capture_pos))state_spu_get(in + at);
    at += 4;
    spu.reverb_cur = (__typeof__(spu.reverb_cur))state_spu_get(in + at);
    at += 4;
    spu.reverb_phase = (__typeof__(spu.reverb_phase))state_spu_get(in + at);
    at += 4;
    spu.noise_timer = (__typeof__(spu.noise_timer))state_spu_get(in + at);
    at += 4;
    spu.noise_level = (__typeof__(spu.noise_level))state_spu_get(in + at);
    at += 4;
    spu.cd_ring_read = (__typeof__(spu.cd_ring_read))state_spu_get(in + at);
    at += 4;
    spu.cd_ring_count = (__typeof__(spu.cd_ring_count))state_spu_get(in + at);
    at += 4;
    spu.initialized = (__typeof__(spu.initialized))state_spu_get(in + at);
    at += 4;
    spu.reverb_input[0][0] =
        (__typeof__(spu.reverb_input[0][0]))state_spu_get(in + at);
    at += 4;
    spu.reverb_output[0][0] =
        (__typeof__(spu.reverb_output[0][0]))state_spu_get(in + at);
    at += 4;
    spu.reverb_input[0][1] =
        (__typeof__(spu.reverb_input[0][1]))state_spu_get(in + at);
    at += 4;
    spu.reverb_output[0][1] =
        (__typeof__(spu.reverb_output[0][1]))state_spu_get(in + at);
    at += 4;
    spu.reverb_input[0][2] =
        (__typeof__(spu.reverb_input[0][2]))state_spu_get(in + at);
    at += 4;
    spu.reverb_output[0][2] =
        (__typeof__(spu.reverb_output[0][2]))state_spu_get(in + at);
    at += 4;
    spu.reverb_input[0][3] =
        (__typeof__(spu.reverb_input[0][3]))state_spu_get(in + at);
    at += 4;
    spu.reverb_output[0][3] =
        (__typeof__(spu.reverb_output[0][3]))state_spu_get(in + at);
    at += 4;
    spu.reverb_input[0][4] =
        (__typeof__(spu.reverb_input[0][4]))state_spu_get(in + at);
    at += 4;
    spu.reverb_output[0][4] =
        (__typeof__(spu.reverb_output[0][4]))state_spu_get(in + at);
    at += 4;
    spu.reverb_input[0][5] =
        (__typeof__(spu.reverb_input[0][5]))state_spu_get(in + at);
    at += 4;
    spu.reverb_output[0][5] =
        (__typeof__(spu.reverb_output[0][5]))state_spu_get(in + at);
    at += 4;
    spu.reverb_input[0][6] =
        (__typeof__(spu.reverb_input[0][6]))state_spu_get(in + at);
    at += 4;
    spu.reverb_output[0][6] =
        (__typeof__(spu.reverb_output[0][6]))state_spu_get(in + at);
    at += 4;
    spu.reverb_input[0][7] =
        (__typeof__(spu.reverb_input[0][7]))state_spu_get(in + at);
    at += 4;
    spu.reverb_output[0][7] =
        (__typeof__(spu.reverb_output[0][7]))state_spu_get(in + at);
    at += 4;
    spu.reverb_input[0][8] =
        (__typeof__(spu.reverb_input[0][8]))state_spu_get(in + at);
    at += 4;
    spu.reverb_output[0][8] =
        (__typeof__(spu.reverb_output[0][8]))state_spu_get(in + at);
    at += 4;
    spu.reverb_input[0][9] =
        (__typeof__(spu.reverb_input[0][9]))state_spu_get(in + at);
    at += 4;
    spu.reverb_output[0][9] =
        (__typeof__(spu.reverb_output[0][9]))state_spu_get(in + at);
    at += 4;
    spu.reverb_input[0][10] =
        (__typeof__(spu.reverb_input[0][10]))state_spu_get(in + at);
    at += 4;
    spu.reverb_output[0][10] =
        (__typeof__(spu.reverb_output[0][10]))state_spu_get(in + at);
    at += 4;
    spu.reverb_input[0][11] =
        (__typeof__(spu.reverb_input[0][11]))state_spu_get(in + at);
    at += 4;
    spu.reverb_output[0][11] =
        (__typeof__(spu.reverb_output[0][11]))state_spu_get(in + at);
    at += 4;
    spu.reverb_input[0][12] =
        (__typeof__(spu.reverb_input[0][12]))state_spu_get(in + at);
    at += 4;
    spu.reverb_output[0][12] =
        (__typeof__(spu.reverb_output[0][12]))state_spu_get(in + at);
    at += 4;
    spu.reverb_input[0][13] =
        (__typeof__(spu.reverb_input[0][13]))state_spu_get(in + at);
    at += 4;
    spu.reverb_output[0][13] =
        (__typeof__(spu.reverb_output[0][13]))state_spu_get(in + at);
    at += 4;
    spu.reverb_input[0][14] =
        (__typeof__(spu.reverb_input[0][14]))state_spu_get(in + at);
    at += 4;
    spu.reverb_output[0][14] =
        (__typeof__(spu.reverb_output[0][14]))state_spu_get(in + at);
    at += 4;
    spu.reverb_input[0][15] =
        (__typeof__(spu.reverb_input[0][15]))state_spu_get(in + at);
    at += 4;
    spu.reverb_output[0][15] =
        (__typeof__(spu.reverb_output[0][15]))state_spu_get(in + at);
    at += 4;
    spu.reverb_input[0][16] =
        (__typeof__(spu.reverb_input[0][16]))state_spu_get(in + at);
    at += 4;
    spu.reverb_output[0][16] =
        (__typeof__(spu.reverb_output[0][16]))state_spu_get(in + at);
    at += 4;
    spu.reverb_input[0][17] =
        (__typeof__(spu.reverb_input[0][17]))state_spu_get(in + at);
    at += 4;
    spu.reverb_output[0][17] =
        (__typeof__(spu.reverb_output[0][17]))state_spu_get(in + at);
    at += 4;
    spu.reverb_input[0][18] =
        (__typeof__(spu.reverb_input[0][18]))state_spu_get(in + at);
    at += 4;
    spu.reverb_output[0][18] =
        (__typeof__(spu.reverb_output[0][18]))state_spu_get(in + at);
    at += 4;
    spu.reverb_input[0][19] =
        (__typeof__(spu.reverb_input[0][19]))state_spu_get(in + at);
    at += 4;
    spu.reverb_output[0][19] =
        (__typeof__(spu.reverb_output[0][19]))state_spu_get(in + at);
    at += 4;
    spu.reverb_input[0][20] =
        (__typeof__(spu.reverb_input[0][20]))state_spu_get(in + at);
    at += 4;
    spu.reverb_output[0][20] =
        (__typeof__(spu.reverb_output[0][20]))state_spu_get(in + at);
    at += 4;
    spu.reverb_input[0][21] =
        (__typeof__(spu.reverb_input[0][21]))state_spu_get(in + at);
    at += 4;
    spu.reverb_output[0][21] =
        (__typeof__(spu.reverb_output[0][21]))state_spu_get(in + at);
    at += 4;
    spu.reverb_input[0][22] =
        (__typeof__(spu.reverb_input[0][22]))state_spu_get(in + at);
    at += 4;
    spu.reverb_output[0][22] =
        (__typeof__(spu.reverb_output[0][22]))state_spu_get(in + at);
    at += 4;
    spu.reverb_input[0][23] =
        (__typeof__(spu.reverb_input[0][23]))state_spu_get(in + at);
    at += 4;
    spu.reverb_output[0][23] =
        (__typeof__(spu.reverb_output[0][23]))state_spu_get(in + at);
    at += 4;
    spu.reverb_input[0][24] =
        (__typeof__(spu.reverb_input[0][24]))state_spu_get(in + at);
    at += 4;
    spu.reverb_output[0][24] =
        (__typeof__(spu.reverb_output[0][24]))state_spu_get(in + at);
    at += 4;
    spu.reverb_input[0][25] =
        (__typeof__(spu.reverb_input[0][25]))state_spu_get(in + at);
    at += 4;
    spu.reverb_output[0][25] =
        (__typeof__(spu.reverb_output[0][25]))state_spu_get(in + at);
    at += 4;
    spu.reverb_input[0][26] =
        (__typeof__(spu.reverb_input[0][26]))state_spu_get(in + at);
    at += 4;
    spu.reverb_output[0][26] =
        (__typeof__(spu.reverb_output[0][26]))state_spu_get(in + at);
    at += 4;
    spu.reverb_input[0][27] =
        (__typeof__(spu.reverb_input[0][27]))state_spu_get(in + at);
    at += 4;
    spu.reverb_output[0][27] =
        (__typeof__(spu.reverb_output[0][27]))state_spu_get(in + at);
    at += 4;
    spu.reverb_input[0][28] =
        (__typeof__(spu.reverb_input[0][28]))state_spu_get(in + at);
    at += 4;
    spu.reverb_output[0][28] =
        (__typeof__(spu.reverb_output[0][28]))state_spu_get(in + at);
    at += 4;
    spu.reverb_input[0][29] =
        (__typeof__(spu.reverb_input[0][29]))state_spu_get(in + at);
    at += 4;
    spu.reverb_output[0][29] =
        (__typeof__(spu.reverb_output[0][29]))state_spu_get(in + at);
    at += 4;
    spu.reverb_input[0][30] =
        (__typeof__(spu.reverb_input[0][30]))state_spu_get(in + at);
    at += 4;
    spu.reverb_output[0][30] =
        (__typeof__(spu.reverb_output[0][30]))state_spu_get(in + at);
    at += 4;
    spu.reverb_input[0][31] =
        (__typeof__(spu.reverb_input[0][31]))state_spu_get(in + at);
    at += 4;
    spu.reverb_output[0][31] =
        (__typeof__(spu.reverb_output[0][31]))state_spu_get(in + at);
    at += 4;
    spu.reverb_input[0][32] =
        (__typeof__(spu.reverb_input[0][32]))state_spu_get(in + at);
    at += 4;
    spu.reverb_output[0][32] =
        (__typeof__(spu.reverb_output[0][32]))state_spu_get(in + at);
    at += 4;
    spu.reverb_input[0][33] =
        (__typeof__(spu.reverb_input[0][33]))state_spu_get(in + at);
    at += 4;
    spu.reverb_output[0][33] =
        (__typeof__(spu.reverb_output[0][33]))state_spu_get(in + at);
    at += 4;
    spu.reverb_input[0][34] =
        (__typeof__(spu.reverb_input[0][34]))state_spu_get(in + at);
    at += 4;
    spu.reverb_output[0][34] =
        (__typeof__(spu.reverb_output[0][34]))state_spu_get(in + at);
    at += 4;
    spu.reverb_input[0][35] =
        (__typeof__(spu.reverb_input[0][35]))state_spu_get(in + at);
    at += 4;
    spu.reverb_output[0][35] =
        (__typeof__(spu.reverb_output[0][35]))state_spu_get(in + at);
    at += 4;
    spu.reverb_input[0][36] =
        (__typeof__(spu.reverb_input[0][36]))state_spu_get(in + at);
    at += 4;
    spu.reverb_output[0][36] =
        (__typeof__(spu.reverb_output[0][36]))state_spu_get(in + at);
    at += 4;
    spu.reverb_input[0][37] =
        (__typeof__(spu.reverb_input[0][37]))state_spu_get(in + at);
    at += 4;
    spu.reverb_output[0][37] =
        (__typeof__(spu.reverb_output[0][37]))state_spu_get(in + at);
    at += 4;
    spu.reverb_input[0][38] =
        (__typeof__(spu.reverb_input[0][38]))state_spu_get(in + at);
    at += 4;
    spu.reverb_output[0][38] =
        (__typeof__(spu.reverb_output[0][38]))state_spu_get(in + at);
    at += 4;
    spu.reverb_input[0][39] =
        (__typeof__(spu.reverb_input[0][39]))state_spu_get(in + at);
    at += 4;
    spu.reverb_output[0][39] =
        (__typeof__(spu.reverb_output[0][39]))state_spu_get(in + at);
    at += 4;
    spu.reverb_input[0][40] =
        (__typeof__(spu.reverb_input[0][40]))state_spu_get(in + at);
    at += 4;
    spu.reverb_output[0][40] =
        (__typeof__(spu.reverb_output[0][40]))state_spu_get(in + at);
    at += 4;
    spu.reverb_input[0][41] =
        (__typeof__(spu.reverb_input[0][41]))state_spu_get(in + at);
    at += 4;
    spu.reverb_output[0][41] =
        (__typeof__(spu.reverb_output[0][41]))state_spu_get(in + at);
    at += 4;
    spu.reverb_input[0][42] =
        (__typeof__(spu.reverb_input[0][42]))state_spu_get(in + at);
    at += 4;
    spu.reverb_output[0][42] =
        (__typeof__(spu.reverb_output[0][42]))state_spu_get(in + at);
    at += 4;
    spu.reverb_input[0][43] =
        (__typeof__(spu.reverb_input[0][43]))state_spu_get(in + at);
    at += 4;
    spu.reverb_output[0][43] =
        (__typeof__(spu.reverb_output[0][43]))state_spu_get(in + at);
    at += 4;
    spu.reverb_input[0][44] =
        (__typeof__(spu.reverb_input[0][44]))state_spu_get(in + at);
    at += 4;
    spu.reverb_output[0][44] =
        (__typeof__(spu.reverb_output[0][44]))state_spu_get(in + at);
    at += 4;
    spu.reverb_input[0][45] =
        (__typeof__(spu.reverb_input[0][45]))state_spu_get(in + at);
    at += 4;
    spu.reverb_output[0][45] =
        (__typeof__(spu.reverb_output[0][45]))state_spu_get(in + at);
    at += 4;
    spu.reverb_input[0][46] =
        (__typeof__(spu.reverb_input[0][46]))state_spu_get(in + at);
    at += 4;
    spu.reverb_output[0][46] =
        (__typeof__(spu.reverb_output[0][46]))state_spu_get(in + at);
    at += 4;
    spu.reverb_input[0][47] =
        (__typeof__(spu.reverb_input[0][47]))state_spu_get(in + at);
    at += 4;
    spu.reverb_output[0][47] =
        (__typeof__(spu.reverb_output[0][47]))state_spu_get(in + at);
    at += 4;
    spu.reverb_input[0][48] =
        (__typeof__(spu.reverb_input[0][48]))state_spu_get(in + at);
    at += 4;
    spu.reverb_output[0][48] =
        (__typeof__(spu.reverb_output[0][48]))state_spu_get(in + at);
    at += 4;
    spu.reverb_input[0][49] =
        (__typeof__(spu.reverb_input[0][49]))state_spu_get(in + at);
    at += 4;
    spu.reverb_output[0][49] =
        (__typeof__(spu.reverb_output[0][49]))state_spu_get(in + at);
    at += 4;
    spu.reverb_input[0][50] =
        (__typeof__(spu.reverb_input[0][50]))state_spu_get(in + at);
    at += 4;
    spu.reverb_output[0][50] =
        (__typeof__(spu.reverb_output[0][50]))state_spu_get(in + at);
    at += 4;
    spu.reverb_input[0][51] =
        (__typeof__(spu.reverb_input[0][51]))state_spu_get(in + at);
    at += 4;
    spu.reverb_output[0][51] =
        (__typeof__(spu.reverb_output[0][51]))state_spu_get(in + at);
    at += 4;
    spu.reverb_input[0][52] =
        (__typeof__(spu.reverb_input[0][52]))state_spu_get(in + at);
    at += 4;
    spu.reverb_output[0][52] =
        (__typeof__(spu.reverb_output[0][52]))state_spu_get(in + at);
    at += 4;
    spu.reverb_input[0][53] =
        (__typeof__(spu.reverb_input[0][53]))state_spu_get(in + at);
    at += 4;
    spu.reverb_output[0][53] =
        (__typeof__(spu.reverb_output[0][53]))state_spu_get(in + at);
    at += 4;
    spu.reverb_input[0][54] =
        (__typeof__(spu.reverb_input[0][54]))state_spu_get(in + at);
    at += 4;
    spu.reverb_output[0][54] =
        (__typeof__(spu.reverb_output[0][54]))state_spu_get(in + at);
    at += 4;
    spu.reverb_input[0][55] =
        (__typeof__(spu.reverb_input[0][55]))state_spu_get(in + at);
    at += 4;
    spu.reverb_output[0][55] =
        (__typeof__(spu.reverb_output[0][55]))state_spu_get(in + at);
    at += 4;
    spu.reverb_input[0][56] =
        (__typeof__(spu.reverb_input[0][56]))state_spu_get(in + at);
    at += 4;
    spu.reverb_output[0][56] =
        (__typeof__(spu.reverb_output[0][56]))state_spu_get(in + at);
    at += 4;
    spu.reverb_input[0][57] =
        (__typeof__(spu.reverb_input[0][57]))state_spu_get(in + at);
    at += 4;
    spu.reverb_output[0][57] =
        (__typeof__(spu.reverb_output[0][57]))state_spu_get(in + at);
    at += 4;
    spu.reverb_input[0][58] =
        (__typeof__(spu.reverb_input[0][58]))state_spu_get(in + at);
    at += 4;
    spu.reverb_output[0][58] =
        (__typeof__(spu.reverb_output[0][58]))state_spu_get(in + at);
    at += 4;
    spu.reverb_input[0][59] =
        (__typeof__(spu.reverb_input[0][59]))state_spu_get(in + at);
    at += 4;
    spu.reverb_output[0][59] =
        (__typeof__(spu.reverb_output[0][59]))state_spu_get(in + at);
    at += 4;
    spu.reverb_input[0][60] =
        (__typeof__(spu.reverb_input[0][60]))state_spu_get(in + at);
    at += 4;
    spu.reverb_output[0][60] =
        (__typeof__(spu.reverb_output[0][60]))state_spu_get(in + at);
    at += 4;
    spu.reverb_input[0][61] =
        (__typeof__(spu.reverb_input[0][61]))state_spu_get(in + at);
    at += 4;
    spu.reverb_output[0][61] =
        (__typeof__(spu.reverb_output[0][61]))state_spu_get(in + at);
    at += 4;
    spu.reverb_input[0][62] =
        (__typeof__(spu.reverb_input[0][62]))state_spu_get(in + at);
    at += 4;
    spu.reverb_output[0][62] =
        (__typeof__(spu.reverb_output[0][62]))state_spu_get(in + at);
    at += 4;
    spu.reverb_input[0][63] =
        (__typeof__(spu.reverb_input[0][63]))state_spu_get(in + at);
    at += 4;
    spu.reverb_output[0][63] =
        (__typeof__(spu.reverb_output[0][63]))state_spu_get(in + at);
    at += 4;
    spu.reverb_input[1][0] =
        (__typeof__(spu.reverb_input[1][0]))state_spu_get(in + at);
    at += 4;
    spu.reverb_output[1][0] =
        (__typeof__(spu.reverb_output[1][0]))state_spu_get(in + at);
    at += 4;
    spu.reverb_input[1][1] =
        (__typeof__(spu.reverb_input[1][1]))state_spu_get(in + at);
    at += 4;
    spu.reverb_output[1][1] =
        (__typeof__(spu.reverb_output[1][1]))state_spu_get(in + at);
    at += 4;
    spu.reverb_input[1][2] =
        (__typeof__(spu.reverb_input[1][2]))state_spu_get(in + at);
    at += 4;
    spu.reverb_output[1][2] =
        (__typeof__(spu.reverb_output[1][2]))state_spu_get(in + at);
    at += 4;
    spu.reverb_input[1][3] =
        (__typeof__(spu.reverb_input[1][3]))state_spu_get(in + at);
    at += 4;
    spu.reverb_output[1][3] =
        (__typeof__(spu.reverb_output[1][3]))state_spu_get(in + at);
    at += 4;
    spu.reverb_input[1][4] =
        (__typeof__(spu.reverb_input[1][4]))state_spu_get(in + at);
    at += 4;
    spu.reverb_output[1][4] =
        (__typeof__(spu.reverb_output[1][4]))state_spu_get(in + at);
    at += 4;
    spu.reverb_input[1][5] =
        (__typeof__(spu.reverb_input[1][5]))state_spu_get(in + at);
    at += 4;
    spu.reverb_output[1][5] =
        (__typeof__(spu.reverb_output[1][5]))state_spu_get(in + at);
    at += 4;
    spu.reverb_input[1][6] =
        (__typeof__(spu.reverb_input[1][6]))state_spu_get(in + at);
    at += 4;
    spu.reverb_output[1][6] =
        (__typeof__(spu.reverb_output[1][6]))state_spu_get(in + at);
    at += 4;
    spu.reverb_input[1][7] =
        (__typeof__(spu.reverb_input[1][7]))state_spu_get(in + at);
    at += 4;
    spu.reverb_output[1][7] =
        (__typeof__(spu.reverb_output[1][7]))state_spu_get(in + at);
    at += 4;
    spu.reverb_input[1][8] =
        (__typeof__(spu.reverb_input[1][8]))state_spu_get(in + at);
    at += 4;
    spu.reverb_output[1][8] =
        (__typeof__(spu.reverb_output[1][8]))state_spu_get(in + at);
    at += 4;
    spu.reverb_input[1][9] =
        (__typeof__(spu.reverb_input[1][9]))state_spu_get(in + at);
    at += 4;
    spu.reverb_output[1][9] =
        (__typeof__(spu.reverb_output[1][9]))state_spu_get(in + at);
    at += 4;
    spu.reverb_input[1][10] =
        (__typeof__(spu.reverb_input[1][10]))state_spu_get(in + at);
    at += 4;
    spu.reverb_output[1][10] =
        (__typeof__(spu.reverb_output[1][10]))state_spu_get(in + at);
    at += 4;
    spu.reverb_input[1][11] =
        (__typeof__(spu.reverb_input[1][11]))state_spu_get(in + at);
    at += 4;
    spu.reverb_output[1][11] =
        (__typeof__(spu.reverb_output[1][11]))state_spu_get(in + at);
    at += 4;
    spu.reverb_input[1][12] =
        (__typeof__(spu.reverb_input[1][12]))state_spu_get(in + at);
    at += 4;
    spu.reverb_output[1][12] =
        (__typeof__(spu.reverb_output[1][12]))state_spu_get(in + at);
    at += 4;
    spu.reverb_input[1][13] =
        (__typeof__(spu.reverb_input[1][13]))state_spu_get(in + at);
    at += 4;
    spu.reverb_output[1][13] =
        (__typeof__(spu.reverb_output[1][13]))state_spu_get(in + at);
    at += 4;
    spu.reverb_input[1][14] =
        (__typeof__(spu.reverb_input[1][14]))state_spu_get(in + at);
    at += 4;
    spu.reverb_output[1][14] =
        (__typeof__(spu.reverb_output[1][14]))state_spu_get(in + at);
    at += 4;
    spu.reverb_input[1][15] =
        (__typeof__(spu.reverb_input[1][15]))state_spu_get(in + at);
    at += 4;
    spu.reverb_output[1][15] =
        (__typeof__(spu.reverb_output[1][15]))state_spu_get(in + at);
    at += 4;
    spu.reverb_input[1][16] =
        (__typeof__(spu.reverb_input[1][16]))state_spu_get(in + at);
    at += 4;
    spu.reverb_output[1][16] =
        (__typeof__(spu.reverb_output[1][16]))state_spu_get(in + at);
    at += 4;
    spu.reverb_input[1][17] =
        (__typeof__(spu.reverb_input[1][17]))state_spu_get(in + at);
    at += 4;
    spu.reverb_output[1][17] =
        (__typeof__(spu.reverb_output[1][17]))state_spu_get(in + at);
    at += 4;
    spu.reverb_input[1][18] =
        (__typeof__(spu.reverb_input[1][18]))state_spu_get(in + at);
    at += 4;
    spu.reverb_output[1][18] =
        (__typeof__(spu.reverb_output[1][18]))state_spu_get(in + at);
    at += 4;
    spu.reverb_input[1][19] =
        (__typeof__(spu.reverb_input[1][19]))state_spu_get(in + at);
    at += 4;
    spu.reverb_output[1][19] =
        (__typeof__(spu.reverb_output[1][19]))state_spu_get(in + at);
    at += 4;
    spu.reverb_input[1][20] =
        (__typeof__(spu.reverb_input[1][20]))state_spu_get(in + at);
    at += 4;
    spu.reverb_output[1][20] =
        (__typeof__(spu.reverb_output[1][20]))state_spu_get(in + at);
    at += 4;
    spu.reverb_input[1][21] =
        (__typeof__(spu.reverb_input[1][21]))state_spu_get(in + at);
    at += 4;
    spu.reverb_output[1][21] =
        (__typeof__(spu.reverb_output[1][21]))state_spu_get(in + at);
    at += 4;
    spu.reverb_input[1][22] =
        (__typeof__(spu.reverb_input[1][22]))state_spu_get(in + at);
    at += 4;
    spu.reverb_output[1][22] =
        (__typeof__(spu.reverb_output[1][22]))state_spu_get(in + at);
    at += 4;
    spu.reverb_input[1][23] =
        (__typeof__(spu.reverb_input[1][23]))state_spu_get(in + at);
    at += 4;
    spu.reverb_output[1][23] =
        (__typeof__(spu.reverb_output[1][23]))state_spu_get(in + at);
    at += 4;
    spu.reverb_input[1][24] =
        (__typeof__(spu.reverb_input[1][24]))state_spu_get(in + at);
    at += 4;
    spu.reverb_output[1][24] =
        (__typeof__(spu.reverb_output[1][24]))state_spu_get(in + at);
    at += 4;
    spu.reverb_input[1][25] =
        (__typeof__(spu.reverb_input[1][25]))state_spu_get(in + at);
    at += 4;
    spu.reverb_output[1][25] =
        (__typeof__(spu.reverb_output[1][25]))state_spu_get(in + at);
    at += 4;
    spu.reverb_input[1][26] =
        (__typeof__(spu.reverb_input[1][26]))state_spu_get(in + at);
    at += 4;
    spu.reverb_output[1][26] =
        (__typeof__(spu.reverb_output[1][26]))state_spu_get(in + at);
    at += 4;
    spu.reverb_input[1][27] =
        (__typeof__(spu.reverb_input[1][27]))state_spu_get(in + at);
    at += 4;
    spu.reverb_output[1][27] =
        (__typeof__(spu.reverb_output[1][27]))state_spu_get(in + at);
    at += 4;
    spu.reverb_input[1][28] =
        (__typeof__(spu.reverb_input[1][28]))state_spu_get(in + at);
    at += 4;
    spu.reverb_output[1][28] =
        (__typeof__(spu.reverb_output[1][28]))state_spu_get(in + at);
    at += 4;
    spu.reverb_input[1][29] =
        (__typeof__(spu.reverb_input[1][29]))state_spu_get(in + at);
    at += 4;
    spu.reverb_output[1][29] =
        (__typeof__(spu.reverb_output[1][29]))state_spu_get(in + at);
    at += 4;
    spu.reverb_input[1][30] =
        (__typeof__(spu.reverb_input[1][30]))state_spu_get(in + at);
    at += 4;
    spu.reverb_output[1][30] =
        (__typeof__(spu.reverb_output[1][30]))state_spu_get(in + at);
    at += 4;
    spu.reverb_input[1][31] =
        (__typeof__(spu.reverb_input[1][31]))state_spu_get(in + at);
    at += 4;
    spu.reverb_output[1][31] =
        (__typeof__(spu.reverb_output[1][31]))state_spu_get(in + at);
    at += 4;
    spu.reverb_input[1][32] =
        (__typeof__(spu.reverb_input[1][32]))state_spu_get(in + at);
    at += 4;
    spu.reverb_output[1][32] =
        (__typeof__(spu.reverb_output[1][32]))state_spu_get(in + at);
    at += 4;
    spu.reverb_input[1][33] =
        (__typeof__(spu.reverb_input[1][33]))state_spu_get(in + at);
    at += 4;
    spu.reverb_output[1][33] =
        (__typeof__(spu.reverb_output[1][33]))state_spu_get(in + at);
    at += 4;
    spu.reverb_input[1][34] =
        (__typeof__(spu.reverb_input[1][34]))state_spu_get(in + at);
    at += 4;
    spu.reverb_output[1][34] =
        (__typeof__(spu.reverb_output[1][34]))state_spu_get(in + at);
    at += 4;
    spu.reverb_input[1][35] =
        (__typeof__(spu.reverb_input[1][35]))state_spu_get(in + at);
    at += 4;
    spu.reverb_output[1][35] =
        (__typeof__(spu.reverb_output[1][35]))state_spu_get(in + at);
    at += 4;
    spu.reverb_input[1][36] =
        (__typeof__(spu.reverb_input[1][36]))state_spu_get(in + at);
    at += 4;
    spu.reverb_output[1][36] =
        (__typeof__(spu.reverb_output[1][36]))state_spu_get(in + at);
    at += 4;
    spu.reverb_input[1][37] =
        (__typeof__(spu.reverb_input[1][37]))state_spu_get(in + at);
    at += 4;
    spu.reverb_output[1][37] =
        (__typeof__(spu.reverb_output[1][37]))state_spu_get(in + at);
    at += 4;
    spu.reverb_input[1][38] =
        (__typeof__(spu.reverb_input[1][38]))state_spu_get(in + at);
    at += 4;
    spu.reverb_output[1][38] =
        (__typeof__(spu.reverb_output[1][38]))state_spu_get(in + at);
    at += 4;
    spu.reverb_input[1][39] =
        (__typeof__(spu.reverb_input[1][39]))state_spu_get(in + at);
    at += 4;
    spu.reverb_output[1][39] =
        (__typeof__(spu.reverb_output[1][39]))state_spu_get(in + at);
    at += 4;
    spu.reverb_input[1][40] =
        (__typeof__(spu.reverb_input[1][40]))state_spu_get(in + at);
    at += 4;
    spu.reverb_output[1][40] =
        (__typeof__(spu.reverb_output[1][40]))state_spu_get(in + at);
    at += 4;
    spu.reverb_input[1][41] =
        (__typeof__(spu.reverb_input[1][41]))state_spu_get(in + at);
    at += 4;
    spu.reverb_output[1][41] =
        (__typeof__(spu.reverb_output[1][41]))state_spu_get(in + at);
    at += 4;
    spu.reverb_input[1][42] =
        (__typeof__(spu.reverb_input[1][42]))state_spu_get(in + at);
    at += 4;
    spu.reverb_output[1][42] =
        (__typeof__(spu.reverb_output[1][42]))state_spu_get(in + at);
    at += 4;
    spu.reverb_input[1][43] =
        (__typeof__(spu.reverb_input[1][43]))state_spu_get(in + at);
    at += 4;
    spu.reverb_output[1][43] =
        (__typeof__(spu.reverb_output[1][43]))state_spu_get(in + at);
    at += 4;
    spu.reverb_input[1][44] =
        (__typeof__(spu.reverb_input[1][44]))state_spu_get(in + at);
    at += 4;
    spu.reverb_output[1][44] =
        (__typeof__(spu.reverb_output[1][44]))state_spu_get(in + at);
    at += 4;
    spu.reverb_input[1][45] =
        (__typeof__(spu.reverb_input[1][45]))state_spu_get(in + at);
    at += 4;
    spu.reverb_output[1][45] =
        (__typeof__(spu.reverb_output[1][45]))state_spu_get(in + at);
    at += 4;
    spu.reverb_input[1][46] =
        (__typeof__(spu.reverb_input[1][46]))state_spu_get(in + at);
    at += 4;
    spu.reverb_output[1][46] =
        (__typeof__(spu.reverb_output[1][46]))state_spu_get(in + at);
    at += 4;
    spu.reverb_input[1][47] =
        (__typeof__(spu.reverb_input[1][47]))state_spu_get(in + at);
    at += 4;
    spu.reverb_output[1][47] =
        (__typeof__(spu.reverb_output[1][47]))state_spu_get(in + at);
    at += 4;
    spu.reverb_input[1][48] =
        (__typeof__(spu.reverb_input[1][48]))state_spu_get(in + at);
    at += 4;
    spu.reverb_output[1][48] =
        (__typeof__(spu.reverb_output[1][48]))state_spu_get(in + at);
    at += 4;
    spu.reverb_input[1][49] =
        (__typeof__(spu.reverb_input[1][49]))state_spu_get(in + at);
    at += 4;
    spu.reverb_output[1][49] =
        (__typeof__(spu.reverb_output[1][49]))state_spu_get(in + at);
    at += 4;
    spu.reverb_input[1][50] =
        (__typeof__(spu.reverb_input[1][50]))state_spu_get(in + at);
    at += 4;
    spu.reverb_output[1][50] =
        (__typeof__(spu.reverb_output[1][50]))state_spu_get(in + at);
    at += 4;
    spu.reverb_input[1][51] =
        (__typeof__(spu.reverb_input[1][51]))state_spu_get(in + at);
    at += 4;
    spu.reverb_output[1][51] =
        (__typeof__(spu.reverb_output[1][51]))state_spu_get(in + at);
    at += 4;
    spu.reverb_input[1][52] =
        (__typeof__(spu.reverb_input[1][52]))state_spu_get(in + at);
    at += 4;
    spu.reverb_output[1][52] =
        (__typeof__(spu.reverb_output[1][52]))state_spu_get(in + at);
    at += 4;
    spu.reverb_input[1][53] =
        (__typeof__(spu.reverb_input[1][53]))state_spu_get(in + at);
    at += 4;
    spu.reverb_output[1][53] =
        (__typeof__(spu.reverb_output[1][53]))state_spu_get(in + at);
    at += 4;
    spu.reverb_input[1][54] =
        (__typeof__(spu.reverb_input[1][54]))state_spu_get(in + at);
    at += 4;
    spu.reverb_output[1][54] =
        (__typeof__(spu.reverb_output[1][54]))state_spu_get(in + at);
    at += 4;
    spu.reverb_input[1][55] =
        (__typeof__(spu.reverb_input[1][55]))state_spu_get(in + at);
    at += 4;
    spu.reverb_output[1][55] =
        (__typeof__(spu.reverb_output[1][55]))state_spu_get(in + at);
    at += 4;
    spu.reverb_input[1][56] =
        (__typeof__(spu.reverb_input[1][56]))state_spu_get(in + at);
    at += 4;
    spu.reverb_output[1][56] =
        (__typeof__(spu.reverb_output[1][56]))state_spu_get(in + at);
    at += 4;
    spu.reverb_input[1][57] =
        (__typeof__(spu.reverb_input[1][57]))state_spu_get(in + at);
    at += 4;
    spu.reverb_output[1][57] =
        (__typeof__(spu.reverb_output[1][57]))state_spu_get(in + at);
    at += 4;
    spu.reverb_input[1][58] =
        (__typeof__(spu.reverb_input[1][58]))state_spu_get(in + at);
    at += 4;
    spu.reverb_output[1][58] =
        (__typeof__(spu.reverb_output[1][58]))state_spu_get(in + at);
    at += 4;
    spu.reverb_input[1][59] =
        (__typeof__(spu.reverb_input[1][59]))state_spu_get(in + at);
    at += 4;
    spu.reverb_output[1][59] =
        (__typeof__(spu.reverb_output[1][59]))state_spu_get(in + at);
    at += 4;
    spu.reverb_input[1][60] =
        (__typeof__(spu.reverb_input[1][60]))state_spu_get(in + at);
    at += 4;
    spu.reverb_output[1][60] =
        (__typeof__(spu.reverb_output[1][60]))state_spu_get(in + at);
    at += 4;
    spu.reverb_input[1][61] =
        (__typeof__(spu.reverb_input[1][61]))state_spu_get(in + at);
    at += 4;
    spu.reverb_output[1][61] =
        (__typeof__(spu.reverb_output[1][61]))state_spu_get(in + at);
    at += 4;
    spu.reverb_input[1][62] =
        (__typeof__(spu.reverb_input[1][62]))state_spu_get(in + at);
    at += 4;
    spu.reverb_output[1][62] =
        (__typeof__(spu.reverb_output[1][62]))state_spu_get(in + at);
    at += 4;
    spu.reverb_input[1][63] =
        (__typeof__(spu.reverb_input[1][63]))state_spu_get(in + at);
    at += 4;
    spu.reverb_output[1][63] =
        (__typeof__(spu.reverb_output[1][63]))state_spu_get(in + at);
    at += 4;
    spu.voice[0].cur_addr =
        (__typeof__(spu.voice[0].cur_addr))state_spu_get(in + at);
    at += 4;
    spu.voice[0].repeat_addr =
        (__typeof__(spu.voice[0].repeat_addr))state_spu_get(in + at);
    at += 4;
    spu.voice[0].hist1 = (__typeof__(spu.voice[0].hist1))state_spu_get(in + at);
    at += 4;
    spu.voice[0].hist2 = (__typeof__(spu.voice[0].hist2))state_spu_get(in + at);
    at += 4;
    spu.voice[0].block_flags =
        (__typeof__(spu.voice[0].block_flags))state_spu_get(in + at);
    at += 4;
    spu.voice[0].sample_idx =
        (__typeof__(spu.voice[0].sample_idx))state_spu_get(in + at);
    at += 4;
    spu.voice[0].spos = (__typeof__(spu.voice[0].spos))state_spu_get(in + at);
    at += 4;
    spu.voice[0].sinc = (__typeof__(spu.voice[0].sinc))state_spu_get(in + at);
    at += 4;
    spu.voice[0].gpos = (__typeof__(spu.voice[0].gpos))state_spu_get(in + at);
    at += 4;
    spu.voice[0].active =
        (__typeof__(spu.voice[0].active))state_spu_get(in + at);
    at += 4;
    spu.voice[0].key_on_pending =
        (__typeof__(spu.voice[0].key_on_pending))state_spu_get(in + at);
    at += 4;
    spu.voice[0].needs_decode =
        (__typeof__(spu.voice[0].needs_decode))state_spu_get(in + at);
    at += 4;
    spu.voice[0].noise_mode =
        (__typeof__(spu.voice[0].noise_mode))state_spu_get(in + at);
    at += 4;
    spu.voice[0].env_vol =
        (__typeof__(spu.voice[0].env_vol))state_spu_get(in + at);
    at += 4;
    spu.voice[0].env_counter =
        (__typeof__(spu.voice[0].env_counter))state_spu_get(in + at);
    at += 4;
    spu.voice[0].env_state =
        (__typeof__(spu.voice[0].env_state))state_spu_get(in + at);
    at += 4;
    spu.voice[0].key_off =
        (__typeof__(spu.voice[0].key_off))state_spu_get(in + at);
    at += 4;
    spu.voice[0].delay_ticks =
        (__typeof__(spu.voice[0].delay_ticks))state_spu_get(in + at);
    at += 4;
    spu.voice[0].adsr_lo =
        (__typeof__(spu.voice[0].adsr_lo))state_spu_get(in + at);
    at += 4;
    spu.voice[0].adsr_hi =
        (__typeof__(spu.voice[0].adsr_hi))state_spu_get(in + at);
    at += 4;
    spu.voice[0].samples[0] =
        (__typeof__(spu.voice[0].samples[0]))state_spu_get(in + at);
    at += 4;
    spu.voice[0].samples[1] =
        (__typeof__(spu.voice[0].samples[1]))state_spu_get(in + at);
    at += 4;
    spu.voice[0].samples[2] =
        (__typeof__(spu.voice[0].samples[2]))state_spu_get(in + at);
    at += 4;
    spu.voice[0].samples[3] =
        (__typeof__(spu.voice[0].samples[3]))state_spu_get(in + at);
    at += 4;
    spu.voice[0].samples[4] =
        (__typeof__(spu.voice[0].samples[4]))state_spu_get(in + at);
    at += 4;
    spu.voice[0].samples[5] =
        (__typeof__(spu.voice[0].samples[5]))state_spu_get(in + at);
    at += 4;
    spu.voice[0].samples[6] =
        (__typeof__(spu.voice[0].samples[6]))state_spu_get(in + at);
    at += 4;
    spu.voice[0].samples[7] =
        (__typeof__(spu.voice[0].samples[7]))state_spu_get(in + at);
    at += 4;
    spu.voice[0].samples[8] =
        (__typeof__(spu.voice[0].samples[8]))state_spu_get(in + at);
    at += 4;
    spu.voice[0].samples[9] =
        (__typeof__(spu.voice[0].samples[9]))state_spu_get(in + at);
    at += 4;
    spu.voice[0].samples[10] =
        (__typeof__(spu.voice[0].samples[10]))state_spu_get(in + at);
    at += 4;
    spu.voice[0].samples[11] =
        (__typeof__(spu.voice[0].samples[11]))state_spu_get(in + at);
    at += 4;
    spu.voice[0].samples[12] =
        (__typeof__(spu.voice[0].samples[12]))state_spu_get(in + at);
    at += 4;
    spu.voice[0].samples[13] =
        (__typeof__(spu.voice[0].samples[13]))state_spu_get(in + at);
    at += 4;
    spu.voice[0].samples[14] =
        (__typeof__(spu.voice[0].samples[14]))state_spu_get(in + at);
    at += 4;
    spu.voice[0].samples[15] =
        (__typeof__(spu.voice[0].samples[15]))state_spu_get(in + at);
    at += 4;
    spu.voice[0].samples[16] =
        (__typeof__(spu.voice[0].samples[16]))state_spu_get(in + at);
    at += 4;
    spu.voice[0].samples[17] =
        (__typeof__(spu.voice[0].samples[17]))state_spu_get(in + at);
    at += 4;
    spu.voice[0].samples[18] =
        (__typeof__(spu.voice[0].samples[18]))state_spu_get(in + at);
    at += 4;
    spu.voice[0].samples[19] =
        (__typeof__(spu.voice[0].samples[19]))state_spu_get(in + at);
    at += 4;
    spu.voice[0].samples[20] =
        (__typeof__(spu.voice[0].samples[20]))state_spu_get(in + at);
    at += 4;
    spu.voice[0].samples[21] =
        (__typeof__(spu.voice[0].samples[21]))state_spu_get(in + at);
    at += 4;
    spu.voice[0].samples[22] =
        (__typeof__(spu.voice[0].samples[22]))state_spu_get(in + at);
    at += 4;
    spu.voice[0].samples[23] =
        (__typeof__(spu.voice[0].samples[23]))state_spu_get(in + at);
    at += 4;
    spu.voice[0].samples[24] =
        (__typeof__(spu.voice[0].samples[24]))state_spu_get(in + at);
    at += 4;
    spu.voice[0].samples[25] =
        (__typeof__(spu.voice[0].samples[25]))state_spu_get(in + at);
    at += 4;
    spu.voice[0].samples[26] =
        (__typeof__(spu.voice[0].samples[26]))state_spu_get(in + at);
    at += 4;
    spu.voice[0].samples[27] =
        (__typeof__(spu.voice[0].samples[27]))state_spu_get(in + at);
    at += 4;
    spu.voice[0].gwin[0] =
        (__typeof__(spu.voice[0].gwin[0]))state_spu_get(in + at);
    at += 4;
    spu.voice[0].gwin[1] =
        (__typeof__(spu.voice[0].gwin[1]))state_spu_get(in + at);
    at += 4;
    spu.voice[0].gwin[2] =
        (__typeof__(spu.voice[0].gwin[2]))state_spu_get(in + at);
    at += 4;
    spu.voice[0].gwin[3] =
        (__typeof__(spu.voice[0].gwin[3]))state_spu_get(in + at);
    at += 4;
    spu.voice[0].volume_current[0] =
        (__typeof__(spu.voice[0].volume_current[0]))state_spu_get(in + at);
    at += 4;
    spu.voice[0].volume_current[1] =
        (__typeof__(spu.voice[0].volume_current[1]))state_spu_get(in + at);
    at += 4;
    spu.voice[1].cur_addr =
        (__typeof__(spu.voice[1].cur_addr))state_spu_get(in + at);
    at += 4;
    spu.voice[1].repeat_addr =
        (__typeof__(spu.voice[1].repeat_addr))state_spu_get(in + at);
    at += 4;
    spu.voice[1].hist1 = (__typeof__(spu.voice[1].hist1))state_spu_get(in + at);
    at += 4;
    spu.voice[1].hist2 = (__typeof__(spu.voice[1].hist2))state_spu_get(in + at);
    at += 4;
    spu.voice[1].block_flags =
        (__typeof__(spu.voice[1].block_flags))state_spu_get(in + at);
    at += 4;
    spu.voice[1].sample_idx =
        (__typeof__(spu.voice[1].sample_idx))state_spu_get(in + at);
    at += 4;
    spu.voice[1].spos = (__typeof__(spu.voice[1].spos))state_spu_get(in + at);
    at += 4;
    spu.voice[1].sinc = (__typeof__(spu.voice[1].sinc))state_spu_get(in + at);
    at += 4;
    spu.voice[1].gpos = (__typeof__(spu.voice[1].gpos))state_spu_get(in + at);
    at += 4;
    spu.voice[1].active =
        (__typeof__(spu.voice[1].active))state_spu_get(in + at);
    at += 4;
    spu.voice[1].key_on_pending =
        (__typeof__(spu.voice[1].key_on_pending))state_spu_get(in + at);
    at += 4;
    spu.voice[1].needs_decode =
        (__typeof__(spu.voice[1].needs_decode))state_spu_get(in + at);
    at += 4;
    spu.voice[1].noise_mode =
        (__typeof__(spu.voice[1].noise_mode))state_spu_get(in + at);
    at += 4;
    spu.voice[1].env_vol =
        (__typeof__(spu.voice[1].env_vol))state_spu_get(in + at);
    at += 4;
    spu.voice[1].env_counter =
        (__typeof__(spu.voice[1].env_counter))state_spu_get(in + at);
    at += 4;
    spu.voice[1].env_state =
        (__typeof__(spu.voice[1].env_state))state_spu_get(in + at);
    at += 4;
    spu.voice[1].key_off =
        (__typeof__(spu.voice[1].key_off))state_spu_get(in + at);
    at += 4;
    spu.voice[1].delay_ticks =
        (__typeof__(spu.voice[1].delay_ticks))state_spu_get(in + at);
    at += 4;
    spu.voice[1].adsr_lo =
        (__typeof__(spu.voice[1].adsr_lo))state_spu_get(in + at);
    at += 4;
    spu.voice[1].adsr_hi =
        (__typeof__(spu.voice[1].adsr_hi))state_spu_get(in + at);
    at += 4;
    spu.voice[1].samples[0] =
        (__typeof__(spu.voice[1].samples[0]))state_spu_get(in + at);
    at += 4;
    spu.voice[1].samples[1] =
        (__typeof__(spu.voice[1].samples[1]))state_spu_get(in + at);
    at += 4;
    spu.voice[1].samples[2] =
        (__typeof__(spu.voice[1].samples[2]))state_spu_get(in + at);
    at += 4;
    spu.voice[1].samples[3] =
        (__typeof__(spu.voice[1].samples[3]))state_spu_get(in + at);
    at += 4;
    spu.voice[1].samples[4] =
        (__typeof__(spu.voice[1].samples[4]))state_spu_get(in + at);
    at += 4;
    spu.voice[1].samples[5] =
        (__typeof__(spu.voice[1].samples[5]))state_spu_get(in + at);
    at += 4;
    spu.voice[1].samples[6] =
        (__typeof__(spu.voice[1].samples[6]))state_spu_get(in + at);
    at += 4;
    spu.voice[1].samples[7] =
        (__typeof__(spu.voice[1].samples[7]))state_spu_get(in + at);
    at += 4;
    spu.voice[1].samples[8] =
        (__typeof__(spu.voice[1].samples[8]))state_spu_get(in + at);
    at += 4;
    spu.voice[1].samples[9] =
        (__typeof__(spu.voice[1].samples[9]))state_spu_get(in + at);
    at += 4;
    spu.voice[1].samples[10] =
        (__typeof__(spu.voice[1].samples[10]))state_spu_get(in + at);
    at += 4;
    spu.voice[1].samples[11] =
        (__typeof__(spu.voice[1].samples[11]))state_spu_get(in + at);
    at += 4;
    spu.voice[1].samples[12] =
        (__typeof__(spu.voice[1].samples[12]))state_spu_get(in + at);
    at += 4;
    spu.voice[1].samples[13] =
        (__typeof__(spu.voice[1].samples[13]))state_spu_get(in + at);
    at += 4;
    spu.voice[1].samples[14] =
        (__typeof__(spu.voice[1].samples[14]))state_spu_get(in + at);
    at += 4;
    spu.voice[1].samples[15] =
        (__typeof__(spu.voice[1].samples[15]))state_spu_get(in + at);
    at += 4;
    spu.voice[1].samples[16] =
        (__typeof__(spu.voice[1].samples[16]))state_spu_get(in + at);
    at += 4;
    spu.voice[1].samples[17] =
        (__typeof__(spu.voice[1].samples[17]))state_spu_get(in + at);
    at += 4;
    spu.voice[1].samples[18] =
        (__typeof__(spu.voice[1].samples[18]))state_spu_get(in + at);
    at += 4;
    spu.voice[1].samples[19] =
        (__typeof__(spu.voice[1].samples[19]))state_spu_get(in + at);
    at += 4;
    spu.voice[1].samples[20] =
        (__typeof__(spu.voice[1].samples[20]))state_spu_get(in + at);
    at += 4;
    spu.voice[1].samples[21] =
        (__typeof__(spu.voice[1].samples[21]))state_spu_get(in + at);
    at += 4;
    spu.voice[1].samples[22] =
        (__typeof__(spu.voice[1].samples[22]))state_spu_get(in + at);
    at += 4;
    spu.voice[1].samples[23] =
        (__typeof__(spu.voice[1].samples[23]))state_spu_get(in + at);
    at += 4;
    spu.voice[1].samples[24] =
        (__typeof__(spu.voice[1].samples[24]))state_spu_get(in + at);
    at += 4;
    spu.voice[1].samples[25] =
        (__typeof__(spu.voice[1].samples[25]))state_spu_get(in + at);
    at += 4;
    spu.voice[1].samples[26] =
        (__typeof__(spu.voice[1].samples[26]))state_spu_get(in + at);
    at += 4;
    spu.voice[1].samples[27] =
        (__typeof__(spu.voice[1].samples[27]))state_spu_get(in + at);
    at += 4;
    spu.voice[1].gwin[0] =
        (__typeof__(spu.voice[1].gwin[0]))state_spu_get(in + at);
    at += 4;
    spu.voice[1].gwin[1] =
        (__typeof__(spu.voice[1].gwin[1]))state_spu_get(in + at);
    at += 4;
    spu.voice[1].gwin[2] =
        (__typeof__(spu.voice[1].gwin[2]))state_spu_get(in + at);
    at += 4;
    spu.voice[1].gwin[3] =
        (__typeof__(spu.voice[1].gwin[3]))state_spu_get(in + at);
    at += 4;
    spu.voice[1].volume_current[0] =
        (__typeof__(spu.voice[1].volume_current[0]))state_spu_get(in + at);
    at += 4;
    spu.voice[1].volume_current[1] =
        (__typeof__(spu.voice[1].volume_current[1]))state_spu_get(in + at);
    at += 4;
    spu.voice[2].cur_addr =
        (__typeof__(spu.voice[2].cur_addr))state_spu_get(in + at);
    at += 4;
    spu.voice[2].repeat_addr =
        (__typeof__(spu.voice[2].repeat_addr))state_spu_get(in + at);
    at += 4;
    spu.voice[2].hist1 = (__typeof__(spu.voice[2].hist1))state_spu_get(in + at);
    at += 4;
    spu.voice[2].hist2 = (__typeof__(spu.voice[2].hist2))state_spu_get(in + at);
    at += 4;
    spu.voice[2].block_flags =
        (__typeof__(spu.voice[2].block_flags))state_spu_get(in + at);
    at += 4;
    spu.voice[2].sample_idx =
        (__typeof__(spu.voice[2].sample_idx))state_spu_get(in + at);
    at += 4;
    spu.voice[2].spos = (__typeof__(spu.voice[2].spos))state_spu_get(in + at);
    at += 4;
    spu.voice[2].sinc = (__typeof__(spu.voice[2].sinc))state_spu_get(in + at);
    at += 4;
    spu.voice[2].gpos = (__typeof__(spu.voice[2].gpos))state_spu_get(in + at);
    at += 4;
    spu.voice[2].active =
        (__typeof__(spu.voice[2].active))state_spu_get(in + at);
    at += 4;
    spu.voice[2].key_on_pending =
        (__typeof__(spu.voice[2].key_on_pending))state_spu_get(in + at);
    at += 4;
    spu.voice[2].needs_decode =
        (__typeof__(spu.voice[2].needs_decode))state_spu_get(in + at);
    at += 4;
    spu.voice[2].noise_mode =
        (__typeof__(spu.voice[2].noise_mode))state_spu_get(in + at);
    at += 4;
    spu.voice[2].env_vol =
        (__typeof__(spu.voice[2].env_vol))state_spu_get(in + at);
    at += 4;
    spu.voice[2].env_counter =
        (__typeof__(spu.voice[2].env_counter))state_spu_get(in + at);
    at += 4;
    spu.voice[2].env_state =
        (__typeof__(spu.voice[2].env_state))state_spu_get(in + at);
    at += 4;
    spu.voice[2].key_off =
        (__typeof__(spu.voice[2].key_off))state_spu_get(in + at);
    at += 4;
    spu.voice[2].delay_ticks =
        (__typeof__(spu.voice[2].delay_ticks))state_spu_get(in + at);
    at += 4;
    spu.voice[2].adsr_lo =
        (__typeof__(spu.voice[2].adsr_lo))state_spu_get(in + at);
    at += 4;
    spu.voice[2].adsr_hi =
        (__typeof__(spu.voice[2].adsr_hi))state_spu_get(in + at);
    at += 4;
    spu.voice[2].samples[0] =
        (__typeof__(spu.voice[2].samples[0]))state_spu_get(in + at);
    at += 4;
    spu.voice[2].samples[1] =
        (__typeof__(spu.voice[2].samples[1]))state_spu_get(in + at);
    at += 4;
    spu.voice[2].samples[2] =
        (__typeof__(spu.voice[2].samples[2]))state_spu_get(in + at);
    at += 4;
    spu.voice[2].samples[3] =
        (__typeof__(spu.voice[2].samples[3]))state_spu_get(in + at);
    at += 4;
    spu.voice[2].samples[4] =
        (__typeof__(spu.voice[2].samples[4]))state_spu_get(in + at);
    at += 4;
    spu.voice[2].samples[5] =
        (__typeof__(spu.voice[2].samples[5]))state_spu_get(in + at);
    at += 4;
    spu.voice[2].samples[6] =
        (__typeof__(spu.voice[2].samples[6]))state_spu_get(in + at);
    at += 4;
    spu.voice[2].samples[7] =
        (__typeof__(spu.voice[2].samples[7]))state_spu_get(in + at);
    at += 4;
    spu.voice[2].samples[8] =
        (__typeof__(spu.voice[2].samples[8]))state_spu_get(in + at);
    at += 4;
    spu.voice[2].samples[9] =
        (__typeof__(spu.voice[2].samples[9]))state_spu_get(in + at);
    at += 4;
    spu.voice[2].samples[10] =
        (__typeof__(spu.voice[2].samples[10]))state_spu_get(in + at);
    at += 4;
    spu.voice[2].samples[11] =
        (__typeof__(spu.voice[2].samples[11]))state_spu_get(in + at);
    at += 4;
    spu.voice[2].samples[12] =
        (__typeof__(spu.voice[2].samples[12]))state_spu_get(in + at);
    at += 4;
    spu.voice[2].samples[13] =
        (__typeof__(spu.voice[2].samples[13]))state_spu_get(in + at);
    at += 4;
    spu.voice[2].samples[14] =
        (__typeof__(spu.voice[2].samples[14]))state_spu_get(in + at);
    at += 4;
    spu.voice[2].samples[15] =
        (__typeof__(spu.voice[2].samples[15]))state_spu_get(in + at);
    at += 4;
    spu.voice[2].samples[16] =
        (__typeof__(spu.voice[2].samples[16]))state_spu_get(in + at);
    at += 4;
    spu.voice[2].samples[17] =
        (__typeof__(spu.voice[2].samples[17]))state_spu_get(in + at);
    at += 4;
    spu.voice[2].samples[18] =
        (__typeof__(spu.voice[2].samples[18]))state_spu_get(in + at);
    at += 4;
    spu.voice[2].samples[19] =
        (__typeof__(spu.voice[2].samples[19]))state_spu_get(in + at);
    at += 4;
    spu.voice[2].samples[20] =
        (__typeof__(spu.voice[2].samples[20]))state_spu_get(in + at);
    at += 4;
    spu.voice[2].samples[21] =
        (__typeof__(spu.voice[2].samples[21]))state_spu_get(in + at);
    at += 4;
    spu.voice[2].samples[22] =
        (__typeof__(spu.voice[2].samples[22]))state_spu_get(in + at);
    at += 4;
    spu.voice[2].samples[23] =
        (__typeof__(spu.voice[2].samples[23]))state_spu_get(in + at);
    at += 4;
    spu.voice[2].samples[24] =
        (__typeof__(spu.voice[2].samples[24]))state_spu_get(in + at);
    at += 4;
    spu.voice[2].samples[25] =
        (__typeof__(spu.voice[2].samples[25]))state_spu_get(in + at);
    at += 4;
    spu.voice[2].samples[26] =
        (__typeof__(spu.voice[2].samples[26]))state_spu_get(in + at);
    at += 4;
    spu.voice[2].samples[27] =
        (__typeof__(spu.voice[2].samples[27]))state_spu_get(in + at);
    at += 4;
    spu.voice[2].gwin[0] =
        (__typeof__(spu.voice[2].gwin[0]))state_spu_get(in + at);
    at += 4;
    spu.voice[2].gwin[1] =
        (__typeof__(spu.voice[2].gwin[1]))state_spu_get(in + at);
    at += 4;
    spu.voice[2].gwin[2] =
        (__typeof__(spu.voice[2].gwin[2]))state_spu_get(in + at);
    at += 4;
    spu.voice[2].gwin[3] =
        (__typeof__(spu.voice[2].gwin[3]))state_spu_get(in + at);
    at += 4;
    spu.voice[2].volume_current[0] =
        (__typeof__(spu.voice[2].volume_current[0]))state_spu_get(in + at);
    at += 4;
    spu.voice[2].volume_current[1] =
        (__typeof__(spu.voice[2].volume_current[1]))state_spu_get(in + at);
    at += 4;
    spu.voice[3].cur_addr =
        (__typeof__(spu.voice[3].cur_addr))state_spu_get(in + at);
    at += 4;
    spu.voice[3].repeat_addr =
        (__typeof__(spu.voice[3].repeat_addr))state_spu_get(in + at);
    at += 4;
    spu.voice[3].hist1 = (__typeof__(spu.voice[3].hist1))state_spu_get(in + at);
    at += 4;
    spu.voice[3].hist2 = (__typeof__(spu.voice[3].hist2))state_spu_get(in + at);
    at += 4;
    spu.voice[3].block_flags =
        (__typeof__(spu.voice[3].block_flags))state_spu_get(in + at);
    at += 4;
    spu.voice[3].sample_idx =
        (__typeof__(spu.voice[3].sample_idx))state_spu_get(in + at);
    at += 4;
    spu.voice[3].spos = (__typeof__(spu.voice[3].spos))state_spu_get(in + at);
    at += 4;
    spu.voice[3].sinc = (__typeof__(spu.voice[3].sinc))state_spu_get(in + at);
    at += 4;
    spu.voice[3].gpos = (__typeof__(spu.voice[3].gpos))state_spu_get(in + at);
    at += 4;
    spu.voice[3].active =
        (__typeof__(spu.voice[3].active))state_spu_get(in + at);
    at += 4;
    spu.voice[3].key_on_pending =
        (__typeof__(spu.voice[3].key_on_pending))state_spu_get(in + at);
    at += 4;
    spu.voice[3].needs_decode =
        (__typeof__(spu.voice[3].needs_decode))state_spu_get(in + at);
    at += 4;
    spu.voice[3].noise_mode =
        (__typeof__(spu.voice[3].noise_mode))state_spu_get(in + at);
    at += 4;
    spu.voice[3].env_vol =
        (__typeof__(spu.voice[3].env_vol))state_spu_get(in + at);
    at += 4;
    spu.voice[3].env_counter =
        (__typeof__(spu.voice[3].env_counter))state_spu_get(in + at);
    at += 4;
    spu.voice[3].env_state =
        (__typeof__(spu.voice[3].env_state))state_spu_get(in + at);
    at += 4;
    spu.voice[3].key_off =
        (__typeof__(spu.voice[3].key_off))state_spu_get(in + at);
    at += 4;
    spu.voice[3].delay_ticks =
        (__typeof__(spu.voice[3].delay_ticks))state_spu_get(in + at);
    at += 4;
    spu.voice[3].adsr_lo =
        (__typeof__(spu.voice[3].adsr_lo))state_spu_get(in + at);
    at += 4;
    spu.voice[3].adsr_hi =
        (__typeof__(spu.voice[3].adsr_hi))state_spu_get(in + at);
    at += 4;
    spu.voice[3].samples[0] =
        (__typeof__(spu.voice[3].samples[0]))state_spu_get(in + at);
    at += 4;
    spu.voice[3].samples[1] =
        (__typeof__(spu.voice[3].samples[1]))state_spu_get(in + at);
    at += 4;
    spu.voice[3].samples[2] =
        (__typeof__(spu.voice[3].samples[2]))state_spu_get(in + at);
    at += 4;
    spu.voice[3].samples[3] =
        (__typeof__(spu.voice[3].samples[3]))state_spu_get(in + at);
    at += 4;
    spu.voice[3].samples[4] =
        (__typeof__(spu.voice[3].samples[4]))state_spu_get(in + at);
    at += 4;
    spu.voice[3].samples[5] =
        (__typeof__(spu.voice[3].samples[5]))state_spu_get(in + at);
    at += 4;
    spu.voice[3].samples[6] =
        (__typeof__(spu.voice[3].samples[6]))state_spu_get(in + at);
    at += 4;
    spu.voice[3].samples[7] =
        (__typeof__(spu.voice[3].samples[7]))state_spu_get(in + at);
    at += 4;
    spu.voice[3].samples[8] =
        (__typeof__(spu.voice[3].samples[8]))state_spu_get(in + at);
    at += 4;
    spu.voice[3].samples[9] =
        (__typeof__(spu.voice[3].samples[9]))state_spu_get(in + at);
    at += 4;
    spu.voice[3].samples[10] =
        (__typeof__(spu.voice[3].samples[10]))state_spu_get(in + at);
    at += 4;
    spu.voice[3].samples[11] =
        (__typeof__(spu.voice[3].samples[11]))state_spu_get(in + at);
    at += 4;
    spu.voice[3].samples[12] =
        (__typeof__(spu.voice[3].samples[12]))state_spu_get(in + at);
    at += 4;
    spu.voice[3].samples[13] =
        (__typeof__(spu.voice[3].samples[13]))state_spu_get(in + at);
    at += 4;
    spu.voice[3].samples[14] =
        (__typeof__(spu.voice[3].samples[14]))state_spu_get(in + at);
    at += 4;
    spu.voice[3].samples[15] =
        (__typeof__(spu.voice[3].samples[15]))state_spu_get(in + at);
    at += 4;
    spu.voice[3].samples[16] =
        (__typeof__(spu.voice[3].samples[16]))state_spu_get(in + at);
    at += 4;
    spu.voice[3].samples[17] =
        (__typeof__(spu.voice[3].samples[17]))state_spu_get(in + at);
    at += 4;
    spu.voice[3].samples[18] =
        (__typeof__(spu.voice[3].samples[18]))state_spu_get(in + at);
    at += 4;
    spu.voice[3].samples[19] =
        (__typeof__(spu.voice[3].samples[19]))state_spu_get(in + at);
    at += 4;
    spu.voice[3].samples[20] =
        (__typeof__(spu.voice[3].samples[20]))state_spu_get(in + at);
    at += 4;
    spu.voice[3].samples[21] =
        (__typeof__(spu.voice[3].samples[21]))state_spu_get(in + at);
    at += 4;
    spu.voice[3].samples[22] =
        (__typeof__(spu.voice[3].samples[22]))state_spu_get(in + at);
    at += 4;
    spu.voice[3].samples[23] =
        (__typeof__(spu.voice[3].samples[23]))state_spu_get(in + at);
    at += 4;
    spu.voice[3].samples[24] =
        (__typeof__(spu.voice[3].samples[24]))state_spu_get(in + at);
    at += 4;
    spu.voice[3].samples[25] =
        (__typeof__(spu.voice[3].samples[25]))state_spu_get(in + at);
    at += 4;
    spu.voice[3].samples[26] =
        (__typeof__(spu.voice[3].samples[26]))state_spu_get(in + at);
    at += 4;
    spu.voice[3].samples[27] =
        (__typeof__(spu.voice[3].samples[27]))state_spu_get(in + at);
    at += 4;
    spu.voice[3].gwin[0] =
        (__typeof__(spu.voice[3].gwin[0]))state_spu_get(in + at);
    at += 4;
    spu.voice[3].gwin[1] =
        (__typeof__(spu.voice[3].gwin[1]))state_spu_get(in + at);
    at += 4;
    spu.voice[3].gwin[2] =
        (__typeof__(spu.voice[3].gwin[2]))state_spu_get(in + at);
    at += 4;
    spu.voice[3].gwin[3] =
        (__typeof__(spu.voice[3].gwin[3]))state_spu_get(in + at);
    at += 4;
    spu.voice[3].volume_current[0] =
        (__typeof__(spu.voice[3].volume_current[0]))state_spu_get(in + at);
    at += 4;
    spu.voice[3].volume_current[1] =
        (__typeof__(spu.voice[3].volume_current[1]))state_spu_get(in + at);
    at += 4;
    spu.voice[4].cur_addr =
        (__typeof__(spu.voice[4].cur_addr))state_spu_get(in + at);
    at += 4;
    spu.voice[4].repeat_addr =
        (__typeof__(spu.voice[4].repeat_addr))state_spu_get(in + at);
    at += 4;
    spu.voice[4].hist1 = (__typeof__(spu.voice[4].hist1))state_spu_get(in + at);
    at += 4;
    spu.voice[4].hist2 = (__typeof__(spu.voice[4].hist2))state_spu_get(in + at);
    at += 4;
    spu.voice[4].block_flags =
        (__typeof__(spu.voice[4].block_flags))state_spu_get(in + at);
    at += 4;
    spu.voice[4].sample_idx =
        (__typeof__(spu.voice[4].sample_idx))state_spu_get(in + at);
    at += 4;
    spu.voice[4].spos = (__typeof__(spu.voice[4].spos))state_spu_get(in + at);
    at += 4;
    spu.voice[4].sinc = (__typeof__(spu.voice[4].sinc))state_spu_get(in + at);
    at += 4;
    spu.voice[4].gpos = (__typeof__(spu.voice[4].gpos))state_spu_get(in + at);
    at += 4;
    spu.voice[4].active =
        (__typeof__(spu.voice[4].active))state_spu_get(in + at);
    at += 4;
    spu.voice[4].key_on_pending =
        (__typeof__(spu.voice[4].key_on_pending))state_spu_get(in + at);
    at += 4;
    spu.voice[4].needs_decode =
        (__typeof__(spu.voice[4].needs_decode))state_spu_get(in + at);
    at += 4;
    spu.voice[4].noise_mode =
        (__typeof__(spu.voice[4].noise_mode))state_spu_get(in + at);
    at += 4;
    spu.voice[4].env_vol =
        (__typeof__(spu.voice[4].env_vol))state_spu_get(in + at);
    at += 4;
    spu.voice[4].env_counter =
        (__typeof__(spu.voice[4].env_counter))state_spu_get(in + at);
    at += 4;
    spu.voice[4].env_state =
        (__typeof__(spu.voice[4].env_state))state_spu_get(in + at);
    at += 4;
    spu.voice[4].key_off =
        (__typeof__(spu.voice[4].key_off))state_spu_get(in + at);
    at += 4;
    spu.voice[4].delay_ticks =
        (__typeof__(spu.voice[4].delay_ticks))state_spu_get(in + at);
    at += 4;
    spu.voice[4].adsr_lo =
        (__typeof__(spu.voice[4].adsr_lo))state_spu_get(in + at);
    at += 4;
    spu.voice[4].adsr_hi =
        (__typeof__(spu.voice[4].adsr_hi))state_spu_get(in + at);
    at += 4;
    spu.voice[4].samples[0] =
        (__typeof__(spu.voice[4].samples[0]))state_spu_get(in + at);
    at += 4;
    spu.voice[4].samples[1] =
        (__typeof__(spu.voice[4].samples[1]))state_spu_get(in + at);
    at += 4;
    spu.voice[4].samples[2] =
        (__typeof__(spu.voice[4].samples[2]))state_spu_get(in + at);
    at += 4;
    spu.voice[4].samples[3] =
        (__typeof__(spu.voice[4].samples[3]))state_spu_get(in + at);
    at += 4;
    spu.voice[4].samples[4] =
        (__typeof__(spu.voice[4].samples[4]))state_spu_get(in + at);
    at += 4;
    spu.voice[4].samples[5] =
        (__typeof__(spu.voice[4].samples[5]))state_spu_get(in + at);
    at += 4;
    spu.voice[4].samples[6] =
        (__typeof__(spu.voice[4].samples[6]))state_spu_get(in + at);
    at += 4;
    spu.voice[4].samples[7] =
        (__typeof__(spu.voice[4].samples[7]))state_spu_get(in + at);
    at += 4;
    spu.voice[4].samples[8] =
        (__typeof__(spu.voice[4].samples[8]))state_spu_get(in + at);
    at += 4;
    spu.voice[4].samples[9] =
        (__typeof__(spu.voice[4].samples[9]))state_spu_get(in + at);
    at += 4;
    spu.voice[4].samples[10] =
        (__typeof__(spu.voice[4].samples[10]))state_spu_get(in + at);
    at += 4;
    spu.voice[4].samples[11] =
        (__typeof__(spu.voice[4].samples[11]))state_spu_get(in + at);
    at += 4;
    spu.voice[4].samples[12] =
        (__typeof__(spu.voice[4].samples[12]))state_spu_get(in + at);
    at += 4;
    spu.voice[4].samples[13] =
        (__typeof__(spu.voice[4].samples[13]))state_spu_get(in + at);
    at += 4;
    spu.voice[4].samples[14] =
        (__typeof__(spu.voice[4].samples[14]))state_spu_get(in + at);
    at += 4;
    spu.voice[4].samples[15] =
        (__typeof__(spu.voice[4].samples[15]))state_spu_get(in + at);
    at += 4;
    spu.voice[4].samples[16] =
        (__typeof__(spu.voice[4].samples[16]))state_spu_get(in + at);
    at += 4;
    spu.voice[4].samples[17] =
        (__typeof__(spu.voice[4].samples[17]))state_spu_get(in + at);
    at += 4;
    spu.voice[4].samples[18] =
        (__typeof__(spu.voice[4].samples[18]))state_spu_get(in + at);
    at += 4;
    spu.voice[4].samples[19] =
        (__typeof__(spu.voice[4].samples[19]))state_spu_get(in + at);
    at += 4;
    spu.voice[4].samples[20] =
        (__typeof__(spu.voice[4].samples[20]))state_spu_get(in + at);
    at += 4;
    spu.voice[4].samples[21] =
        (__typeof__(spu.voice[4].samples[21]))state_spu_get(in + at);
    at += 4;
    spu.voice[4].samples[22] =
        (__typeof__(spu.voice[4].samples[22]))state_spu_get(in + at);
    at += 4;
    spu.voice[4].samples[23] =
        (__typeof__(spu.voice[4].samples[23]))state_spu_get(in + at);
    at += 4;
    spu.voice[4].samples[24] =
        (__typeof__(spu.voice[4].samples[24]))state_spu_get(in + at);
    at += 4;
    spu.voice[4].samples[25] =
        (__typeof__(spu.voice[4].samples[25]))state_spu_get(in + at);
    at += 4;
    spu.voice[4].samples[26] =
        (__typeof__(spu.voice[4].samples[26]))state_spu_get(in + at);
    at += 4;
    spu.voice[4].samples[27] =
        (__typeof__(spu.voice[4].samples[27]))state_spu_get(in + at);
    at += 4;
    spu.voice[4].gwin[0] =
        (__typeof__(spu.voice[4].gwin[0]))state_spu_get(in + at);
    at += 4;
    spu.voice[4].gwin[1] =
        (__typeof__(spu.voice[4].gwin[1]))state_spu_get(in + at);
    at += 4;
    spu.voice[4].gwin[2] =
        (__typeof__(spu.voice[4].gwin[2]))state_spu_get(in + at);
    at += 4;
    spu.voice[4].gwin[3] =
        (__typeof__(spu.voice[4].gwin[3]))state_spu_get(in + at);
    at += 4;
    spu.voice[4].volume_current[0] =
        (__typeof__(spu.voice[4].volume_current[0]))state_spu_get(in + at);
    at += 4;
    spu.voice[4].volume_current[1] =
        (__typeof__(spu.voice[4].volume_current[1]))state_spu_get(in + at);
    at += 4;
    spu.voice[5].cur_addr =
        (__typeof__(spu.voice[5].cur_addr))state_spu_get(in + at);
    at += 4;
    spu.voice[5].repeat_addr =
        (__typeof__(spu.voice[5].repeat_addr))state_spu_get(in + at);
    at += 4;
    spu.voice[5].hist1 = (__typeof__(spu.voice[5].hist1))state_spu_get(in + at);
    at += 4;
    spu.voice[5].hist2 = (__typeof__(spu.voice[5].hist2))state_spu_get(in + at);
    at += 4;
    spu.voice[5].block_flags =
        (__typeof__(spu.voice[5].block_flags))state_spu_get(in + at);
    at += 4;
    spu.voice[5].sample_idx =
        (__typeof__(spu.voice[5].sample_idx))state_spu_get(in + at);
    at += 4;
    spu.voice[5].spos = (__typeof__(spu.voice[5].spos))state_spu_get(in + at);
    at += 4;
    spu.voice[5].sinc = (__typeof__(spu.voice[5].sinc))state_spu_get(in + at);
    at += 4;
    spu.voice[5].gpos = (__typeof__(spu.voice[5].gpos))state_spu_get(in + at);
    at += 4;
    spu.voice[5].active =
        (__typeof__(spu.voice[5].active))state_spu_get(in + at);
    at += 4;
    spu.voice[5].key_on_pending =
        (__typeof__(spu.voice[5].key_on_pending))state_spu_get(in + at);
    at += 4;
    spu.voice[5].needs_decode =
        (__typeof__(spu.voice[5].needs_decode))state_spu_get(in + at);
    at += 4;
    spu.voice[5].noise_mode =
        (__typeof__(spu.voice[5].noise_mode))state_spu_get(in + at);
    at += 4;
    spu.voice[5].env_vol =
        (__typeof__(spu.voice[5].env_vol))state_spu_get(in + at);
    at += 4;
    spu.voice[5].env_counter =
        (__typeof__(spu.voice[5].env_counter))state_spu_get(in + at);
    at += 4;
    spu.voice[5].env_state =
        (__typeof__(spu.voice[5].env_state))state_spu_get(in + at);
    at += 4;
    spu.voice[5].key_off =
        (__typeof__(spu.voice[5].key_off))state_spu_get(in + at);
    at += 4;
    spu.voice[5].delay_ticks =
        (__typeof__(spu.voice[5].delay_ticks))state_spu_get(in + at);
    at += 4;
    spu.voice[5].adsr_lo =
        (__typeof__(spu.voice[5].adsr_lo))state_spu_get(in + at);
    at += 4;
    spu.voice[5].adsr_hi =
        (__typeof__(spu.voice[5].adsr_hi))state_spu_get(in + at);
    at += 4;
    spu.voice[5].samples[0] =
        (__typeof__(spu.voice[5].samples[0]))state_spu_get(in + at);
    at += 4;
    spu.voice[5].samples[1] =
        (__typeof__(spu.voice[5].samples[1]))state_spu_get(in + at);
    at += 4;
    spu.voice[5].samples[2] =
        (__typeof__(spu.voice[5].samples[2]))state_spu_get(in + at);
    at += 4;
    spu.voice[5].samples[3] =
        (__typeof__(spu.voice[5].samples[3]))state_spu_get(in + at);
    at += 4;
    spu.voice[5].samples[4] =
        (__typeof__(spu.voice[5].samples[4]))state_spu_get(in + at);
    at += 4;
    spu.voice[5].samples[5] =
        (__typeof__(spu.voice[5].samples[5]))state_spu_get(in + at);
    at += 4;
    spu.voice[5].samples[6] =
        (__typeof__(spu.voice[5].samples[6]))state_spu_get(in + at);
    at += 4;
    spu.voice[5].samples[7] =
        (__typeof__(spu.voice[5].samples[7]))state_spu_get(in + at);
    at += 4;
    spu.voice[5].samples[8] =
        (__typeof__(spu.voice[5].samples[8]))state_spu_get(in + at);
    at += 4;
    spu.voice[5].samples[9] =
        (__typeof__(spu.voice[5].samples[9]))state_spu_get(in + at);
    at += 4;
    spu.voice[5].samples[10] =
        (__typeof__(spu.voice[5].samples[10]))state_spu_get(in + at);
    at += 4;
    spu.voice[5].samples[11] =
        (__typeof__(spu.voice[5].samples[11]))state_spu_get(in + at);
    at += 4;
    spu.voice[5].samples[12] =
        (__typeof__(spu.voice[5].samples[12]))state_spu_get(in + at);
    at += 4;
    spu.voice[5].samples[13] =
        (__typeof__(spu.voice[5].samples[13]))state_spu_get(in + at);
    at += 4;
    spu.voice[5].samples[14] =
        (__typeof__(spu.voice[5].samples[14]))state_spu_get(in + at);
    at += 4;
    spu.voice[5].samples[15] =
        (__typeof__(spu.voice[5].samples[15]))state_spu_get(in + at);
    at += 4;
    spu.voice[5].samples[16] =
        (__typeof__(spu.voice[5].samples[16]))state_spu_get(in + at);
    at += 4;
    spu.voice[5].samples[17] =
        (__typeof__(spu.voice[5].samples[17]))state_spu_get(in + at);
    at += 4;
    spu.voice[5].samples[18] =
        (__typeof__(spu.voice[5].samples[18]))state_spu_get(in + at);
    at += 4;
    spu.voice[5].samples[19] =
        (__typeof__(spu.voice[5].samples[19]))state_spu_get(in + at);
    at += 4;
    spu.voice[5].samples[20] =
        (__typeof__(spu.voice[5].samples[20]))state_spu_get(in + at);
    at += 4;
    spu.voice[5].samples[21] =
        (__typeof__(spu.voice[5].samples[21]))state_spu_get(in + at);
    at += 4;
    spu.voice[5].samples[22] =
        (__typeof__(spu.voice[5].samples[22]))state_spu_get(in + at);
    at += 4;
    spu.voice[5].samples[23] =
        (__typeof__(spu.voice[5].samples[23]))state_spu_get(in + at);
    at += 4;
    spu.voice[5].samples[24] =
        (__typeof__(spu.voice[5].samples[24]))state_spu_get(in + at);
    at += 4;
    spu.voice[5].samples[25] =
        (__typeof__(spu.voice[5].samples[25]))state_spu_get(in + at);
    at += 4;
    spu.voice[5].samples[26] =
        (__typeof__(spu.voice[5].samples[26]))state_spu_get(in + at);
    at += 4;
    spu.voice[5].samples[27] =
        (__typeof__(spu.voice[5].samples[27]))state_spu_get(in + at);
    at += 4;
    spu.voice[5].gwin[0] =
        (__typeof__(spu.voice[5].gwin[0]))state_spu_get(in + at);
    at += 4;
    spu.voice[5].gwin[1] =
        (__typeof__(spu.voice[5].gwin[1]))state_spu_get(in + at);
    at += 4;
    spu.voice[5].gwin[2] =
        (__typeof__(spu.voice[5].gwin[2]))state_spu_get(in + at);
    at += 4;
    spu.voice[5].gwin[3] =
        (__typeof__(spu.voice[5].gwin[3]))state_spu_get(in + at);
    at += 4;
    spu.voice[5].volume_current[0] =
        (__typeof__(spu.voice[5].volume_current[0]))state_spu_get(in + at);
    at += 4;
    spu.voice[5].volume_current[1] =
        (__typeof__(spu.voice[5].volume_current[1]))state_spu_get(in + at);
    at += 4;
    spu.voice[6].cur_addr =
        (__typeof__(spu.voice[6].cur_addr))state_spu_get(in + at);
    at += 4;
    spu.voice[6].repeat_addr =
        (__typeof__(spu.voice[6].repeat_addr))state_spu_get(in + at);
    at += 4;
    spu.voice[6].hist1 = (__typeof__(spu.voice[6].hist1))state_spu_get(in + at);
    at += 4;
    spu.voice[6].hist2 = (__typeof__(spu.voice[6].hist2))state_spu_get(in + at);
    at += 4;
    spu.voice[6].block_flags =
        (__typeof__(spu.voice[6].block_flags))state_spu_get(in + at);
    at += 4;
    spu.voice[6].sample_idx =
        (__typeof__(spu.voice[6].sample_idx))state_spu_get(in + at);
    at += 4;
    spu.voice[6].spos = (__typeof__(spu.voice[6].spos))state_spu_get(in + at);
    at += 4;
    spu.voice[6].sinc = (__typeof__(spu.voice[6].sinc))state_spu_get(in + at);
    at += 4;
    spu.voice[6].gpos = (__typeof__(spu.voice[6].gpos))state_spu_get(in + at);
    at += 4;
    spu.voice[6].active =
        (__typeof__(spu.voice[6].active))state_spu_get(in + at);
    at += 4;
    spu.voice[6].key_on_pending =
        (__typeof__(spu.voice[6].key_on_pending))state_spu_get(in + at);
    at += 4;
    spu.voice[6].needs_decode =
        (__typeof__(spu.voice[6].needs_decode))state_spu_get(in + at);
    at += 4;
    spu.voice[6].noise_mode =
        (__typeof__(spu.voice[6].noise_mode))state_spu_get(in + at);
    at += 4;
    spu.voice[6].env_vol =
        (__typeof__(spu.voice[6].env_vol))state_spu_get(in + at);
    at += 4;
    spu.voice[6].env_counter =
        (__typeof__(spu.voice[6].env_counter))state_spu_get(in + at);
    at += 4;
    spu.voice[6].env_state =
        (__typeof__(spu.voice[6].env_state))state_spu_get(in + at);
    at += 4;
    spu.voice[6].key_off =
        (__typeof__(spu.voice[6].key_off))state_spu_get(in + at);
    at += 4;
    spu.voice[6].delay_ticks =
        (__typeof__(spu.voice[6].delay_ticks))state_spu_get(in + at);
    at += 4;
    spu.voice[6].adsr_lo =
        (__typeof__(spu.voice[6].adsr_lo))state_spu_get(in + at);
    at += 4;
    spu.voice[6].adsr_hi =
        (__typeof__(spu.voice[6].adsr_hi))state_spu_get(in + at);
    at += 4;
    spu.voice[6].samples[0] =
        (__typeof__(spu.voice[6].samples[0]))state_spu_get(in + at);
    at += 4;
    spu.voice[6].samples[1] =
        (__typeof__(spu.voice[6].samples[1]))state_spu_get(in + at);
    at += 4;
    spu.voice[6].samples[2] =
        (__typeof__(spu.voice[6].samples[2]))state_spu_get(in + at);
    at += 4;
    spu.voice[6].samples[3] =
        (__typeof__(spu.voice[6].samples[3]))state_spu_get(in + at);
    at += 4;
    spu.voice[6].samples[4] =
        (__typeof__(spu.voice[6].samples[4]))state_spu_get(in + at);
    at += 4;
    spu.voice[6].samples[5] =
        (__typeof__(spu.voice[6].samples[5]))state_spu_get(in + at);
    at += 4;
    spu.voice[6].samples[6] =
        (__typeof__(spu.voice[6].samples[6]))state_spu_get(in + at);
    at += 4;
    spu.voice[6].samples[7] =
        (__typeof__(spu.voice[6].samples[7]))state_spu_get(in + at);
    at += 4;
    spu.voice[6].samples[8] =
        (__typeof__(spu.voice[6].samples[8]))state_spu_get(in + at);
    at += 4;
    spu.voice[6].samples[9] =
        (__typeof__(spu.voice[6].samples[9]))state_spu_get(in + at);
    at += 4;
    spu.voice[6].samples[10] =
        (__typeof__(spu.voice[6].samples[10]))state_spu_get(in + at);
    at += 4;
    spu.voice[6].samples[11] =
        (__typeof__(spu.voice[6].samples[11]))state_spu_get(in + at);
    at += 4;
    spu.voice[6].samples[12] =
        (__typeof__(spu.voice[6].samples[12]))state_spu_get(in + at);
    at += 4;
    spu.voice[6].samples[13] =
        (__typeof__(spu.voice[6].samples[13]))state_spu_get(in + at);
    at += 4;
    spu.voice[6].samples[14] =
        (__typeof__(spu.voice[6].samples[14]))state_spu_get(in + at);
    at += 4;
    spu.voice[6].samples[15] =
        (__typeof__(spu.voice[6].samples[15]))state_spu_get(in + at);
    at += 4;
    spu.voice[6].samples[16] =
        (__typeof__(spu.voice[6].samples[16]))state_spu_get(in + at);
    at += 4;
    spu.voice[6].samples[17] =
        (__typeof__(spu.voice[6].samples[17]))state_spu_get(in + at);
    at += 4;
    spu.voice[6].samples[18] =
        (__typeof__(spu.voice[6].samples[18]))state_spu_get(in + at);
    at += 4;
    spu.voice[6].samples[19] =
        (__typeof__(spu.voice[6].samples[19]))state_spu_get(in + at);
    at += 4;
    spu.voice[6].samples[20] =
        (__typeof__(spu.voice[6].samples[20]))state_spu_get(in + at);
    at += 4;
    spu.voice[6].samples[21] =
        (__typeof__(spu.voice[6].samples[21]))state_spu_get(in + at);
    at += 4;
    spu.voice[6].samples[22] =
        (__typeof__(spu.voice[6].samples[22]))state_spu_get(in + at);
    at += 4;
    spu.voice[6].samples[23] =
        (__typeof__(spu.voice[6].samples[23]))state_spu_get(in + at);
    at += 4;
    spu.voice[6].samples[24] =
        (__typeof__(spu.voice[6].samples[24]))state_spu_get(in + at);
    at += 4;
    spu.voice[6].samples[25] =
        (__typeof__(spu.voice[6].samples[25]))state_spu_get(in + at);
    at += 4;
    spu.voice[6].samples[26] =
        (__typeof__(spu.voice[6].samples[26]))state_spu_get(in + at);
    at += 4;
    spu.voice[6].samples[27] =
        (__typeof__(spu.voice[6].samples[27]))state_spu_get(in + at);
    at += 4;
    spu.voice[6].gwin[0] =
        (__typeof__(spu.voice[6].gwin[0]))state_spu_get(in + at);
    at += 4;
    spu.voice[6].gwin[1] =
        (__typeof__(spu.voice[6].gwin[1]))state_spu_get(in + at);
    at += 4;
    spu.voice[6].gwin[2] =
        (__typeof__(spu.voice[6].gwin[2]))state_spu_get(in + at);
    at += 4;
    spu.voice[6].gwin[3] =
        (__typeof__(spu.voice[6].gwin[3]))state_spu_get(in + at);
    at += 4;
    spu.voice[6].volume_current[0] =
        (__typeof__(spu.voice[6].volume_current[0]))state_spu_get(in + at);
    at += 4;
    spu.voice[6].volume_current[1] =
        (__typeof__(spu.voice[6].volume_current[1]))state_spu_get(in + at);
    at += 4;
    spu.voice[7].cur_addr =
        (__typeof__(spu.voice[7].cur_addr))state_spu_get(in + at);
    at += 4;
    spu.voice[7].repeat_addr =
        (__typeof__(spu.voice[7].repeat_addr))state_spu_get(in + at);
    at += 4;
    spu.voice[7].hist1 = (__typeof__(spu.voice[7].hist1))state_spu_get(in + at);
    at += 4;
    spu.voice[7].hist2 = (__typeof__(spu.voice[7].hist2))state_spu_get(in + at);
    at += 4;
    spu.voice[7].block_flags =
        (__typeof__(spu.voice[7].block_flags))state_spu_get(in + at);
    at += 4;
    spu.voice[7].sample_idx =
        (__typeof__(spu.voice[7].sample_idx))state_spu_get(in + at);
    at += 4;
    spu.voice[7].spos = (__typeof__(spu.voice[7].spos))state_spu_get(in + at);
    at += 4;
    spu.voice[7].sinc = (__typeof__(spu.voice[7].sinc))state_spu_get(in + at);
    at += 4;
    spu.voice[7].gpos = (__typeof__(spu.voice[7].gpos))state_spu_get(in + at);
    at += 4;
    spu.voice[7].active =
        (__typeof__(spu.voice[7].active))state_spu_get(in + at);
    at += 4;
    spu.voice[7].key_on_pending =
        (__typeof__(spu.voice[7].key_on_pending))state_spu_get(in + at);
    at += 4;
    spu.voice[7].needs_decode =
        (__typeof__(spu.voice[7].needs_decode))state_spu_get(in + at);
    at += 4;
    spu.voice[7].noise_mode =
        (__typeof__(spu.voice[7].noise_mode))state_spu_get(in + at);
    at += 4;
    spu.voice[7].env_vol =
        (__typeof__(spu.voice[7].env_vol))state_spu_get(in + at);
    at += 4;
    spu.voice[7].env_counter =
        (__typeof__(spu.voice[7].env_counter))state_spu_get(in + at);
    at += 4;
    spu.voice[7].env_state =
        (__typeof__(spu.voice[7].env_state))state_spu_get(in + at);
    at += 4;
    spu.voice[7].key_off =
        (__typeof__(spu.voice[7].key_off))state_spu_get(in + at);
    at += 4;
    spu.voice[7].delay_ticks =
        (__typeof__(spu.voice[7].delay_ticks))state_spu_get(in + at);
    at += 4;
    spu.voice[7].adsr_lo =
        (__typeof__(spu.voice[7].adsr_lo))state_spu_get(in + at);
    at += 4;
    spu.voice[7].adsr_hi =
        (__typeof__(spu.voice[7].adsr_hi))state_spu_get(in + at);
    at += 4;
    spu.voice[7].samples[0] =
        (__typeof__(spu.voice[7].samples[0]))state_spu_get(in + at);
    at += 4;
    spu.voice[7].samples[1] =
        (__typeof__(spu.voice[7].samples[1]))state_spu_get(in + at);
    at += 4;
    spu.voice[7].samples[2] =
        (__typeof__(spu.voice[7].samples[2]))state_spu_get(in + at);
    at += 4;
    spu.voice[7].samples[3] =
        (__typeof__(spu.voice[7].samples[3]))state_spu_get(in + at);
    at += 4;
    spu.voice[7].samples[4] =
        (__typeof__(spu.voice[7].samples[4]))state_spu_get(in + at);
    at += 4;
    spu.voice[7].samples[5] =
        (__typeof__(spu.voice[7].samples[5]))state_spu_get(in + at);
    at += 4;
    spu.voice[7].samples[6] =
        (__typeof__(spu.voice[7].samples[6]))state_spu_get(in + at);
    at += 4;
    spu.voice[7].samples[7] =
        (__typeof__(spu.voice[7].samples[7]))state_spu_get(in + at);
    at += 4;
    spu.voice[7].samples[8] =
        (__typeof__(spu.voice[7].samples[8]))state_spu_get(in + at);
    at += 4;
    spu.voice[7].samples[9] =
        (__typeof__(spu.voice[7].samples[9]))state_spu_get(in + at);
    at += 4;
    spu.voice[7].samples[10] =
        (__typeof__(spu.voice[7].samples[10]))state_spu_get(in + at);
    at += 4;
    spu.voice[7].samples[11] =
        (__typeof__(spu.voice[7].samples[11]))state_spu_get(in + at);
    at += 4;
    spu.voice[7].samples[12] =
        (__typeof__(spu.voice[7].samples[12]))state_spu_get(in + at);
    at += 4;
    spu.voice[7].samples[13] =
        (__typeof__(spu.voice[7].samples[13]))state_spu_get(in + at);
    at += 4;
    spu.voice[7].samples[14] =
        (__typeof__(spu.voice[7].samples[14]))state_spu_get(in + at);
    at += 4;
    spu.voice[7].samples[15] =
        (__typeof__(spu.voice[7].samples[15]))state_spu_get(in + at);
    at += 4;
    spu.voice[7].samples[16] =
        (__typeof__(spu.voice[7].samples[16]))state_spu_get(in + at);
    at += 4;
    spu.voice[7].samples[17] =
        (__typeof__(spu.voice[7].samples[17]))state_spu_get(in + at);
    at += 4;
    spu.voice[7].samples[18] =
        (__typeof__(spu.voice[7].samples[18]))state_spu_get(in + at);
    at += 4;
    spu.voice[7].samples[19] =
        (__typeof__(spu.voice[7].samples[19]))state_spu_get(in + at);
    at += 4;
    spu.voice[7].samples[20] =
        (__typeof__(spu.voice[7].samples[20]))state_spu_get(in + at);
    at += 4;
    spu.voice[7].samples[21] =
        (__typeof__(spu.voice[7].samples[21]))state_spu_get(in + at);
    at += 4;
    spu.voice[7].samples[22] =
        (__typeof__(spu.voice[7].samples[22]))state_spu_get(in + at);
    at += 4;
    spu.voice[7].samples[23] =
        (__typeof__(spu.voice[7].samples[23]))state_spu_get(in + at);
    at += 4;
    spu.voice[7].samples[24] =
        (__typeof__(spu.voice[7].samples[24]))state_spu_get(in + at);
    at += 4;
    spu.voice[7].samples[25] =
        (__typeof__(spu.voice[7].samples[25]))state_spu_get(in + at);
    at += 4;
    spu.voice[7].samples[26] =
        (__typeof__(spu.voice[7].samples[26]))state_spu_get(in + at);
    at += 4;
    spu.voice[7].samples[27] =
        (__typeof__(spu.voice[7].samples[27]))state_spu_get(in + at);
    at += 4;
    spu.voice[7].gwin[0] =
        (__typeof__(spu.voice[7].gwin[0]))state_spu_get(in + at);
    at += 4;
    spu.voice[7].gwin[1] =
        (__typeof__(spu.voice[7].gwin[1]))state_spu_get(in + at);
    at += 4;
    spu.voice[7].gwin[2] =
        (__typeof__(spu.voice[7].gwin[2]))state_spu_get(in + at);
    at += 4;
    spu.voice[7].gwin[3] =
        (__typeof__(spu.voice[7].gwin[3]))state_spu_get(in + at);
    at += 4;
    spu.voice[7].volume_current[0] =
        (__typeof__(spu.voice[7].volume_current[0]))state_spu_get(in + at);
    at += 4;
    spu.voice[7].volume_current[1] =
        (__typeof__(spu.voice[7].volume_current[1]))state_spu_get(in + at);
    at += 4;
    spu.voice[8].cur_addr =
        (__typeof__(spu.voice[8].cur_addr))state_spu_get(in + at);
    at += 4;
    spu.voice[8].repeat_addr =
        (__typeof__(spu.voice[8].repeat_addr))state_spu_get(in + at);
    at += 4;
    spu.voice[8].hist1 = (__typeof__(spu.voice[8].hist1))state_spu_get(in + at);
    at += 4;
    spu.voice[8].hist2 = (__typeof__(spu.voice[8].hist2))state_spu_get(in + at);
    at += 4;
    spu.voice[8].block_flags =
        (__typeof__(spu.voice[8].block_flags))state_spu_get(in + at);
    at += 4;
    spu.voice[8].sample_idx =
        (__typeof__(spu.voice[8].sample_idx))state_spu_get(in + at);
    at += 4;
    spu.voice[8].spos = (__typeof__(spu.voice[8].spos))state_spu_get(in + at);
    at += 4;
    spu.voice[8].sinc = (__typeof__(spu.voice[8].sinc))state_spu_get(in + at);
    at += 4;
    spu.voice[8].gpos = (__typeof__(spu.voice[8].gpos))state_spu_get(in + at);
    at += 4;
    spu.voice[8].active =
        (__typeof__(spu.voice[8].active))state_spu_get(in + at);
    at += 4;
    spu.voice[8].key_on_pending =
        (__typeof__(spu.voice[8].key_on_pending))state_spu_get(in + at);
    at += 4;
    spu.voice[8].needs_decode =
        (__typeof__(spu.voice[8].needs_decode))state_spu_get(in + at);
    at += 4;
    spu.voice[8].noise_mode =
        (__typeof__(spu.voice[8].noise_mode))state_spu_get(in + at);
    at += 4;
    spu.voice[8].env_vol =
        (__typeof__(spu.voice[8].env_vol))state_spu_get(in + at);
    at += 4;
    spu.voice[8].env_counter =
        (__typeof__(spu.voice[8].env_counter))state_spu_get(in + at);
    at += 4;
    spu.voice[8].env_state =
        (__typeof__(spu.voice[8].env_state))state_spu_get(in + at);
    at += 4;
    spu.voice[8].key_off =
        (__typeof__(spu.voice[8].key_off))state_spu_get(in + at);
    at += 4;
    spu.voice[8].delay_ticks =
        (__typeof__(spu.voice[8].delay_ticks))state_spu_get(in + at);
    at += 4;
    spu.voice[8].adsr_lo =
        (__typeof__(spu.voice[8].adsr_lo))state_spu_get(in + at);
    at += 4;
    spu.voice[8].adsr_hi =
        (__typeof__(spu.voice[8].adsr_hi))state_spu_get(in + at);
    at += 4;
    spu.voice[8].samples[0] =
        (__typeof__(spu.voice[8].samples[0]))state_spu_get(in + at);
    at += 4;
    spu.voice[8].samples[1] =
        (__typeof__(spu.voice[8].samples[1]))state_spu_get(in + at);
    at += 4;
    spu.voice[8].samples[2] =
        (__typeof__(spu.voice[8].samples[2]))state_spu_get(in + at);
    at += 4;
    spu.voice[8].samples[3] =
        (__typeof__(spu.voice[8].samples[3]))state_spu_get(in + at);
    at += 4;
    spu.voice[8].samples[4] =
        (__typeof__(spu.voice[8].samples[4]))state_spu_get(in + at);
    at += 4;
    spu.voice[8].samples[5] =
        (__typeof__(spu.voice[8].samples[5]))state_spu_get(in + at);
    at += 4;
    spu.voice[8].samples[6] =
        (__typeof__(spu.voice[8].samples[6]))state_spu_get(in + at);
    at += 4;
    spu.voice[8].samples[7] =
        (__typeof__(spu.voice[8].samples[7]))state_spu_get(in + at);
    at += 4;
    spu.voice[8].samples[8] =
        (__typeof__(spu.voice[8].samples[8]))state_spu_get(in + at);
    at += 4;
    spu.voice[8].samples[9] =
        (__typeof__(spu.voice[8].samples[9]))state_spu_get(in + at);
    at += 4;
    spu.voice[8].samples[10] =
        (__typeof__(spu.voice[8].samples[10]))state_spu_get(in + at);
    at += 4;
    spu.voice[8].samples[11] =
        (__typeof__(spu.voice[8].samples[11]))state_spu_get(in + at);
    at += 4;
    spu.voice[8].samples[12] =
        (__typeof__(spu.voice[8].samples[12]))state_spu_get(in + at);
    at += 4;
    spu.voice[8].samples[13] =
        (__typeof__(spu.voice[8].samples[13]))state_spu_get(in + at);
    at += 4;
    spu.voice[8].samples[14] =
        (__typeof__(spu.voice[8].samples[14]))state_spu_get(in + at);
    at += 4;
    spu.voice[8].samples[15] =
        (__typeof__(spu.voice[8].samples[15]))state_spu_get(in + at);
    at += 4;
    spu.voice[8].samples[16] =
        (__typeof__(spu.voice[8].samples[16]))state_spu_get(in + at);
    at += 4;
    spu.voice[8].samples[17] =
        (__typeof__(spu.voice[8].samples[17]))state_spu_get(in + at);
    at += 4;
    spu.voice[8].samples[18] =
        (__typeof__(spu.voice[8].samples[18]))state_spu_get(in + at);
    at += 4;
    spu.voice[8].samples[19] =
        (__typeof__(spu.voice[8].samples[19]))state_spu_get(in + at);
    at += 4;
    spu.voice[8].samples[20] =
        (__typeof__(spu.voice[8].samples[20]))state_spu_get(in + at);
    at += 4;
    spu.voice[8].samples[21] =
        (__typeof__(spu.voice[8].samples[21]))state_spu_get(in + at);
    at += 4;
    spu.voice[8].samples[22] =
        (__typeof__(spu.voice[8].samples[22]))state_spu_get(in + at);
    at += 4;
    spu.voice[8].samples[23] =
        (__typeof__(spu.voice[8].samples[23]))state_spu_get(in + at);
    at += 4;
    spu.voice[8].samples[24] =
        (__typeof__(spu.voice[8].samples[24]))state_spu_get(in + at);
    at += 4;
    spu.voice[8].samples[25] =
        (__typeof__(spu.voice[8].samples[25]))state_spu_get(in + at);
    at += 4;
    spu.voice[8].samples[26] =
        (__typeof__(spu.voice[8].samples[26]))state_spu_get(in + at);
    at += 4;
    spu.voice[8].samples[27] =
        (__typeof__(spu.voice[8].samples[27]))state_spu_get(in + at);
    at += 4;
    spu.voice[8].gwin[0] =
        (__typeof__(spu.voice[8].gwin[0]))state_spu_get(in + at);
    at += 4;
    spu.voice[8].gwin[1] =
        (__typeof__(spu.voice[8].gwin[1]))state_spu_get(in + at);
    at += 4;
    spu.voice[8].gwin[2] =
        (__typeof__(spu.voice[8].gwin[2]))state_spu_get(in + at);
    at += 4;
    spu.voice[8].gwin[3] =
        (__typeof__(spu.voice[8].gwin[3]))state_spu_get(in + at);
    at += 4;
    spu.voice[8].volume_current[0] =
        (__typeof__(spu.voice[8].volume_current[0]))state_spu_get(in + at);
    at += 4;
    spu.voice[8].volume_current[1] =
        (__typeof__(spu.voice[8].volume_current[1]))state_spu_get(in + at);
    at += 4;
    spu.voice[9].cur_addr =
        (__typeof__(spu.voice[9].cur_addr))state_spu_get(in + at);
    at += 4;
    spu.voice[9].repeat_addr =
        (__typeof__(spu.voice[9].repeat_addr))state_spu_get(in + at);
    at += 4;
    spu.voice[9].hist1 = (__typeof__(spu.voice[9].hist1))state_spu_get(in + at);
    at += 4;
    spu.voice[9].hist2 = (__typeof__(spu.voice[9].hist2))state_spu_get(in + at);
    at += 4;
    spu.voice[9].block_flags =
        (__typeof__(spu.voice[9].block_flags))state_spu_get(in + at);
    at += 4;
    spu.voice[9].sample_idx =
        (__typeof__(spu.voice[9].sample_idx))state_spu_get(in + at);
    at += 4;
    spu.voice[9].spos = (__typeof__(spu.voice[9].spos))state_spu_get(in + at);
    at += 4;
    spu.voice[9].sinc = (__typeof__(spu.voice[9].sinc))state_spu_get(in + at);
    at += 4;
    spu.voice[9].gpos = (__typeof__(spu.voice[9].gpos))state_spu_get(in + at);
    at += 4;
    spu.voice[9].active =
        (__typeof__(spu.voice[9].active))state_spu_get(in + at);
    at += 4;
    spu.voice[9].key_on_pending =
        (__typeof__(spu.voice[9].key_on_pending))state_spu_get(in + at);
    at += 4;
    spu.voice[9].needs_decode =
        (__typeof__(spu.voice[9].needs_decode))state_spu_get(in + at);
    at += 4;
    spu.voice[9].noise_mode =
        (__typeof__(spu.voice[9].noise_mode))state_spu_get(in + at);
    at += 4;
    spu.voice[9].env_vol =
        (__typeof__(spu.voice[9].env_vol))state_spu_get(in + at);
    at += 4;
    spu.voice[9].env_counter =
        (__typeof__(spu.voice[9].env_counter))state_spu_get(in + at);
    at += 4;
    spu.voice[9].env_state =
        (__typeof__(spu.voice[9].env_state))state_spu_get(in + at);
    at += 4;
    spu.voice[9].key_off =
        (__typeof__(spu.voice[9].key_off))state_spu_get(in + at);
    at += 4;
    spu.voice[9].delay_ticks =
        (__typeof__(spu.voice[9].delay_ticks))state_spu_get(in + at);
    at += 4;
    spu.voice[9].adsr_lo =
        (__typeof__(spu.voice[9].adsr_lo))state_spu_get(in + at);
    at += 4;
    spu.voice[9].adsr_hi =
        (__typeof__(spu.voice[9].adsr_hi))state_spu_get(in + at);
    at += 4;
    spu.voice[9].samples[0] =
        (__typeof__(spu.voice[9].samples[0]))state_spu_get(in + at);
    at += 4;
    spu.voice[9].samples[1] =
        (__typeof__(spu.voice[9].samples[1]))state_spu_get(in + at);
    at += 4;
    spu.voice[9].samples[2] =
        (__typeof__(spu.voice[9].samples[2]))state_spu_get(in + at);
    at += 4;
    spu.voice[9].samples[3] =
        (__typeof__(spu.voice[9].samples[3]))state_spu_get(in + at);
    at += 4;
    spu.voice[9].samples[4] =
        (__typeof__(spu.voice[9].samples[4]))state_spu_get(in + at);
    at += 4;
    spu.voice[9].samples[5] =
        (__typeof__(spu.voice[9].samples[5]))state_spu_get(in + at);
    at += 4;
    spu.voice[9].samples[6] =
        (__typeof__(spu.voice[9].samples[6]))state_spu_get(in + at);
    at += 4;
    spu.voice[9].samples[7] =
        (__typeof__(spu.voice[9].samples[7]))state_spu_get(in + at);
    at += 4;
    spu.voice[9].samples[8] =
        (__typeof__(spu.voice[9].samples[8]))state_spu_get(in + at);
    at += 4;
    spu.voice[9].samples[9] =
        (__typeof__(spu.voice[9].samples[9]))state_spu_get(in + at);
    at += 4;
    spu.voice[9].samples[10] =
        (__typeof__(spu.voice[9].samples[10]))state_spu_get(in + at);
    at += 4;
    spu.voice[9].samples[11] =
        (__typeof__(spu.voice[9].samples[11]))state_spu_get(in + at);
    at += 4;
    spu.voice[9].samples[12] =
        (__typeof__(spu.voice[9].samples[12]))state_spu_get(in + at);
    at += 4;
    spu.voice[9].samples[13] =
        (__typeof__(spu.voice[9].samples[13]))state_spu_get(in + at);
    at += 4;
    spu.voice[9].samples[14] =
        (__typeof__(spu.voice[9].samples[14]))state_spu_get(in + at);
    at += 4;
    spu.voice[9].samples[15] =
        (__typeof__(spu.voice[9].samples[15]))state_spu_get(in + at);
    at += 4;
    spu.voice[9].samples[16] =
        (__typeof__(spu.voice[9].samples[16]))state_spu_get(in + at);
    at += 4;
    spu.voice[9].samples[17] =
        (__typeof__(spu.voice[9].samples[17]))state_spu_get(in + at);
    at += 4;
    spu.voice[9].samples[18] =
        (__typeof__(spu.voice[9].samples[18]))state_spu_get(in + at);
    at += 4;
    spu.voice[9].samples[19] =
        (__typeof__(spu.voice[9].samples[19]))state_spu_get(in + at);
    at += 4;
    spu.voice[9].samples[20] =
        (__typeof__(spu.voice[9].samples[20]))state_spu_get(in + at);
    at += 4;
    spu.voice[9].samples[21] =
        (__typeof__(spu.voice[9].samples[21]))state_spu_get(in + at);
    at += 4;
    spu.voice[9].samples[22] =
        (__typeof__(spu.voice[9].samples[22]))state_spu_get(in + at);
    at += 4;
    spu.voice[9].samples[23] =
        (__typeof__(spu.voice[9].samples[23]))state_spu_get(in + at);
    at += 4;
    spu.voice[9].samples[24] =
        (__typeof__(spu.voice[9].samples[24]))state_spu_get(in + at);
    at += 4;
    spu.voice[9].samples[25] =
        (__typeof__(spu.voice[9].samples[25]))state_spu_get(in + at);
    at += 4;
    spu.voice[9].samples[26] =
        (__typeof__(spu.voice[9].samples[26]))state_spu_get(in + at);
    at += 4;
    spu.voice[9].samples[27] =
        (__typeof__(spu.voice[9].samples[27]))state_spu_get(in + at);
    at += 4;
    spu.voice[9].gwin[0] =
        (__typeof__(spu.voice[9].gwin[0]))state_spu_get(in + at);
    at += 4;
    spu.voice[9].gwin[1] =
        (__typeof__(spu.voice[9].gwin[1]))state_spu_get(in + at);
    at += 4;
    spu.voice[9].gwin[2] =
        (__typeof__(spu.voice[9].gwin[2]))state_spu_get(in + at);
    at += 4;
    spu.voice[9].gwin[3] =
        (__typeof__(spu.voice[9].gwin[3]))state_spu_get(in + at);
    at += 4;
    spu.voice[9].volume_current[0] =
        (__typeof__(spu.voice[9].volume_current[0]))state_spu_get(in + at);
    at += 4;
    spu.voice[9].volume_current[1] =
        (__typeof__(spu.voice[9].volume_current[1]))state_spu_get(in + at);
    at += 4;
    spu.voice[10].cur_addr =
        (__typeof__(spu.voice[10].cur_addr))state_spu_get(in + at);
    at += 4;
    spu.voice[10].repeat_addr =
        (__typeof__(spu.voice[10].repeat_addr))state_spu_get(in + at);
    at += 4;
    spu.voice[10].hist1 =
        (__typeof__(spu.voice[10].hist1))state_spu_get(in + at);
    at += 4;
    spu.voice[10].hist2 =
        (__typeof__(spu.voice[10].hist2))state_spu_get(in + at);
    at += 4;
    spu.voice[10].block_flags =
        (__typeof__(spu.voice[10].block_flags))state_spu_get(in + at);
    at += 4;
    spu.voice[10].sample_idx =
        (__typeof__(spu.voice[10].sample_idx))state_spu_get(in + at);
    at += 4;
    spu.voice[10].spos = (__typeof__(spu.voice[10].spos))state_spu_get(in + at);
    at += 4;
    spu.voice[10].sinc = (__typeof__(spu.voice[10].sinc))state_spu_get(in + at);
    at += 4;
    spu.voice[10].gpos = (__typeof__(spu.voice[10].gpos))state_spu_get(in + at);
    at += 4;
    spu.voice[10].active =
        (__typeof__(spu.voice[10].active))state_spu_get(in + at);
    at += 4;
    spu.voice[10].key_on_pending =
        (__typeof__(spu.voice[10].key_on_pending))state_spu_get(in + at);
    at += 4;
    spu.voice[10].needs_decode =
        (__typeof__(spu.voice[10].needs_decode))state_spu_get(in + at);
    at += 4;
    spu.voice[10].noise_mode =
        (__typeof__(spu.voice[10].noise_mode))state_spu_get(in + at);
    at += 4;
    spu.voice[10].env_vol =
        (__typeof__(spu.voice[10].env_vol))state_spu_get(in + at);
    at += 4;
    spu.voice[10].env_counter =
        (__typeof__(spu.voice[10].env_counter))state_spu_get(in + at);
    at += 4;
    spu.voice[10].env_state =
        (__typeof__(spu.voice[10].env_state))state_spu_get(in + at);
    at += 4;
    spu.voice[10].key_off =
        (__typeof__(spu.voice[10].key_off))state_spu_get(in + at);
    at += 4;
    spu.voice[10].delay_ticks =
        (__typeof__(spu.voice[10].delay_ticks))state_spu_get(in + at);
    at += 4;
    spu.voice[10].adsr_lo =
        (__typeof__(spu.voice[10].adsr_lo))state_spu_get(in + at);
    at += 4;
    spu.voice[10].adsr_hi =
        (__typeof__(spu.voice[10].adsr_hi))state_spu_get(in + at);
    at += 4;
    spu.voice[10].samples[0] =
        (__typeof__(spu.voice[10].samples[0]))state_spu_get(in + at);
    at += 4;
    spu.voice[10].samples[1] =
        (__typeof__(spu.voice[10].samples[1]))state_spu_get(in + at);
    at += 4;
    spu.voice[10].samples[2] =
        (__typeof__(spu.voice[10].samples[2]))state_spu_get(in + at);
    at += 4;
    spu.voice[10].samples[3] =
        (__typeof__(spu.voice[10].samples[3]))state_spu_get(in + at);
    at += 4;
    spu.voice[10].samples[4] =
        (__typeof__(spu.voice[10].samples[4]))state_spu_get(in + at);
    at += 4;
    spu.voice[10].samples[5] =
        (__typeof__(spu.voice[10].samples[5]))state_spu_get(in + at);
    at += 4;
    spu.voice[10].samples[6] =
        (__typeof__(spu.voice[10].samples[6]))state_spu_get(in + at);
    at += 4;
    spu.voice[10].samples[7] =
        (__typeof__(spu.voice[10].samples[7]))state_spu_get(in + at);
    at += 4;
    spu.voice[10].samples[8] =
        (__typeof__(spu.voice[10].samples[8]))state_spu_get(in + at);
    at += 4;
    spu.voice[10].samples[9] =
        (__typeof__(spu.voice[10].samples[9]))state_spu_get(in + at);
    at += 4;
    spu.voice[10].samples[10] =
        (__typeof__(spu.voice[10].samples[10]))state_spu_get(in + at);
    at += 4;
    spu.voice[10].samples[11] =
        (__typeof__(spu.voice[10].samples[11]))state_spu_get(in + at);
    at += 4;
    spu.voice[10].samples[12] =
        (__typeof__(spu.voice[10].samples[12]))state_spu_get(in + at);
    at += 4;
    spu.voice[10].samples[13] =
        (__typeof__(spu.voice[10].samples[13]))state_spu_get(in + at);
    at += 4;
    spu.voice[10].samples[14] =
        (__typeof__(spu.voice[10].samples[14]))state_spu_get(in + at);
    at += 4;
    spu.voice[10].samples[15] =
        (__typeof__(spu.voice[10].samples[15]))state_spu_get(in + at);
    at += 4;
    spu.voice[10].samples[16] =
        (__typeof__(spu.voice[10].samples[16]))state_spu_get(in + at);
    at += 4;
    spu.voice[10].samples[17] =
        (__typeof__(spu.voice[10].samples[17]))state_spu_get(in + at);
    at += 4;
    spu.voice[10].samples[18] =
        (__typeof__(spu.voice[10].samples[18]))state_spu_get(in + at);
    at += 4;
    spu.voice[10].samples[19] =
        (__typeof__(spu.voice[10].samples[19]))state_spu_get(in + at);
    at += 4;
    spu.voice[10].samples[20] =
        (__typeof__(spu.voice[10].samples[20]))state_spu_get(in + at);
    at += 4;
    spu.voice[10].samples[21] =
        (__typeof__(spu.voice[10].samples[21]))state_spu_get(in + at);
    at += 4;
    spu.voice[10].samples[22] =
        (__typeof__(spu.voice[10].samples[22]))state_spu_get(in + at);
    at += 4;
    spu.voice[10].samples[23] =
        (__typeof__(spu.voice[10].samples[23]))state_spu_get(in + at);
    at += 4;
    spu.voice[10].samples[24] =
        (__typeof__(spu.voice[10].samples[24]))state_spu_get(in + at);
    at += 4;
    spu.voice[10].samples[25] =
        (__typeof__(spu.voice[10].samples[25]))state_spu_get(in + at);
    at += 4;
    spu.voice[10].samples[26] =
        (__typeof__(spu.voice[10].samples[26]))state_spu_get(in + at);
    at += 4;
    spu.voice[10].samples[27] =
        (__typeof__(spu.voice[10].samples[27]))state_spu_get(in + at);
    at += 4;
    spu.voice[10].gwin[0] =
        (__typeof__(spu.voice[10].gwin[0]))state_spu_get(in + at);
    at += 4;
    spu.voice[10].gwin[1] =
        (__typeof__(spu.voice[10].gwin[1]))state_spu_get(in + at);
    at += 4;
    spu.voice[10].gwin[2] =
        (__typeof__(spu.voice[10].gwin[2]))state_spu_get(in + at);
    at += 4;
    spu.voice[10].gwin[3] =
        (__typeof__(spu.voice[10].gwin[3]))state_spu_get(in + at);
    at += 4;
    spu.voice[10].volume_current[0] =
        (__typeof__(spu.voice[10].volume_current[0]))state_spu_get(in + at);
    at += 4;
    spu.voice[10].volume_current[1] =
        (__typeof__(spu.voice[10].volume_current[1]))state_spu_get(in + at);
    at += 4;
    spu.voice[11].cur_addr =
        (__typeof__(spu.voice[11].cur_addr))state_spu_get(in + at);
    at += 4;
    spu.voice[11].repeat_addr =
        (__typeof__(spu.voice[11].repeat_addr))state_spu_get(in + at);
    at += 4;
    spu.voice[11].hist1 =
        (__typeof__(spu.voice[11].hist1))state_spu_get(in + at);
    at += 4;
    spu.voice[11].hist2 =
        (__typeof__(spu.voice[11].hist2))state_spu_get(in + at);
    at += 4;
    spu.voice[11].block_flags =
        (__typeof__(spu.voice[11].block_flags))state_spu_get(in + at);
    at += 4;
    spu.voice[11].sample_idx =
        (__typeof__(spu.voice[11].sample_idx))state_spu_get(in + at);
    at += 4;
    spu.voice[11].spos = (__typeof__(spu.voice[11].spos))state_spu_get(in + at);
    at += 4;
    spu.voice[11].sinc = (__typeof__(spu.voice[11].sinc))state_spu_get(in + at);
    at += 4;
    spu.voice[11].gpos = (__typeof__(spu.voice[11].gpos))state_spu_get(in + at);
    at += 4;
    spu.voice[11].active =
        (__typeof__(spu.voice[11].active))state_spu_get(in + at);
    at += 4;
    spu.voice[11].key_on_pending =
        (__typeof__(spu.voice[11].key_on_pending))state_spu_get(in + at);
    at += 4;
    spu.voice[11].needs_decode =
        (__typeof__(spu.voice[11].needs_decode))state_spu_get(in + at);
    at += 4;
    spu.voice[11].noise_mode =
        (__typeof__(spu.voice[11].noise_mode))state_spu_get(in + at);
    at += 4;
    spu.voice[11].env_vol =
        (__typeof__(spu.voice[11].env_vol))state_spu_get(in + at);
    at += 4;
    spu.voice[11].env_counter =
        (__typeof__(spu.voice[11].env_counter))state_spu_get(in + at);
    at += 4;
    spu.voice[11].env_state =
        (__typeof__(spu.voice[11].env_state))state_spu_get(in + at);
    at += 4;
    spu.voice[11].key_off =
        (__typeof__(spu.voice[11].key_off))state_spu_get(in + at);
    at += 4;
    spu.voice[11].delay_ticks =
        (__typeof__(spu.voice[11].delay_ticks))state_spu_get(in + at);
    at += 4;
    spu.voice[11].adsr_lo =
        (__typeof__(spu.voice[11].adsr_lo))state_spu_get(in + at);
    at += 4;
    spu.voice[11].adsr_hi =
        (__typeof__(spu.voice[11].adsr_hi))state_spu_get(in + at);
    at += 4;
    spu.voice[11].samples[0] =
        (__typeof__(spu.voice[11].samples[0]))state_spu_get(in + at);
    at += 4;
    spu.voice[11].samples[1] =
        (__typeof__(spu.voice[11].samples[1]))state_spu_get(in + at);
    at += 4;
    spu.voice[11].samples[2] =
        (__typeof__(spu.voice[11].samples[2]))state_spu_get(in + at);
    at += 4;
    spu.voice[11].samples[3] =
        (__typeof__(spu.voice[11].samples[3]))state_spu_get(in + at);
    at += 4;
    spu.voice[11].samples[4] =
        (__typeof__(spu.voice[11].samples[4]))state_spu_get(in + at);
    at += 4;
    spu.voice[11].samples[5] =
        (__typeof__(spu.voice[11].samples[5]))state_spu_get(in + at);
    at += 4;
    spu.voice[11].samples[6] =
        (__typeof__(spu.voice[11].samples[6]))state_spu_get(in + at);
    at += 4;
    spu.voice[11].samples[7] =
        (__typeof__(spu.voice[11].samples[7]))state_spu_get(in + at);
    at += 4;
    spu.voice[11].samples[8] =
        (__typeof__(spu.voice[11].samples[8]))state_spu_get(in + at);
    at += 4;
    spu.voice[11].samples[9] =
        (__typeof__(spu.voice[11].samples[9]))state_spu_get(in + at);
    at += 4;
    spu.voice[11].samples[10] =
        (__typeof__(spu.voice[11].samples[10]))state_spu_get(in + at);
    at += 4;
    spu.voice[11].samples[11] =
        (__typeof__(spu.voice[11].samples[11]))state_spu_get(in + at);
    at += 4;
    spu.voice[11].samples[12] =
        (__typeof__(spu.voice[11].samples[12]))state_spu_get(in + at);
    at += 4;
    spu.voice[11].samples[13] =
        (__typeof__(spu.voice[11].samples[13]))state_spu_get(in + at);
    at += 4;
    spu.voice[11].samples[14] =
        (__typeof__(spu.voice[11].samples[14]))state_spu_get(in + at);
    at += 4;
    spu.voice[11].samples[15] =
        (__typeof__(spu.voice[11].samples[15]))state_spu_get(in + at);
    at += 4;
    spu.voice[11].samples[16] =
        (__typeof__(spu.voice[11].samples[16]))state_spu_get(in + at);
    at += 4;
    spu.voice[11].samples[17] =
        (__typeof__(spu.voice[11].samples[17]))state_spu_get(in + at);
    at += 4;
    spu.voice[11].samples[18] =
        (__typeof__(spu.voice[11].samples[18]))state_spu_get(in + at);
    at += 4;
    spu.voice[11].samples[19] =
        (__typeof__(spu.voice[11].samples[19]))state_spu_get(in + at);
    at += 4;
    spu.voice[11].samples[20] =
        (__typeof__(spu.voice[11].samples[20]))state_spu_get(in + at);
    at += 4;
    spu.voice[11].samples[21] =
        (__typeof__(spu.voice[11].samples[21]))state_spu_get(in + at);
    at += 4;
    spu.voice[11].samples[22] =
        (__typeof__(spu.voice[11].samples[22]))state_spu_get(in + at);
    at += 4;
    spu.voice[11].samples[23] =
        (__typeof__(spu.voice[11].samples[23]))state_spu_get(in + at);
    at += 4;
    spu.voice[11].samples[24] =
        (__typeof__(spu.voice[11].samples[24]))state_spu_get(in + at);
    at += 4;
    spu.voice[11].samples[25] =
        (__typeof__(spu.voice[11].samples[25]))state_spu_get(in + at);
    at += 4;
    spu.voice[11].samples[26] =
        (__typeof__(spu.voice[11].samples[26]))state_spu_get(in + at);
    at += 4;
    spu.voice[11].samples[27] =
        (__typeof__(spu.voice[11].samples[27]))state_spu_get(in + at);
    at += 4;
    spu.voice[11].gwin[0] =
        (__typeof__(spu.voice[11].gwin[0]))state_spu_get(in + at);
    at += 4;
    spu.voice[11].gwin[1] =
        (__typeof__(spu.voice[11].gwin[1]))state_spu_get(in + at);
    at += 4;
    spu.voice[11].gwin[2] =
        (__typeof__(spu.voice[11].gwin[2]))state_spu_get(in + at);
    at += 4;
    spu.voice[11].gwin[3] =
        (__typeof__(spu.voice[11].gwin[3]))state_spu_get(in + at);
    at += 4;
    spu.voice[11].volume_current[0] =
        (__typeof__(spu.voice[11].volume_current[0]))state_spu_get(in + at);
    at += 4;
    spu.voice[11].volume_current[1] =
        (__typeof__(spu.voice[11].volume_current[1]))state_spu_get(in + at);
    at += 4;
    spu.voice[12].cur_addr =
        (__typeof__(spu.voice[12].cur_addr))state_spu_get(in + at);
    at += 4;
    spu.voice[12].repeat_addr =
        (__typeof__(spu.voice[12].repeat_addr))state_spu_get(in + at);
    at += 4;
    spu.voice[12].hist1 =
        (__typeof__(spu.voice[12].hist1))state_spu_get(in + at);
    at += 4;
    spu.voice[12].hist2 =
        (__typeof__(spu.voice[12].hist2))state_spu_get(in + at);
    at += 4;
    spu.voice[12].block_flags =
        (__typeof__(spu.voice[12].block_flags))state_spu_get(in + at);
    at += 4;
    spu.voice[12].sample_idx =
        (__typeof__(spu.voice[12].sample_idx))state_spu_get(in + at);
    at += 4;
    spu.voice[12].spos = (__typeof__(spu.voice[12].spos))state_spu_get(in + at);
    at += 4;
    spu.voice[12].sinc = (__typeof__(spu.voice[12].sinc))state_spu_get(in + at);
    at += 4;
    spu.voice[12].gpos = (__typeof__(spu.voice[12].gpos))state_spu_get(in + at);
    at += 4;
    spu.voice[12].active =
        (__typeof__(spu.voice[12].active))state_spu_get(in + at);
    at += 4;
    spu.voice[12].key_on_pending =
        (__typeof__(spu.voice[12].key_on_pending))state_spu_get(in + at);
    at += 4;
    spu.voice[12].needs_decode =
        (__typeof__(spu.voice[12].needs_decode))state_spu_get(in + at);
    at += 4;
    spu.voice[12].noise_mode =
        (__typeof__(spu.voice[12].noise_mode))state_spu_get(in + at);
    at += 4;
    spu.voice[12].env_vol =
        (__typeof__(spu.voice[12].env_vol))state_spu_get(in + at);
    at += 4;
    spu.voice[12].env_counter =
        (__typeof__(spu.voice[12].env_counter))state_spu_get(in + at);
    at += 4;
    spu.voice[12].env_state =
        (__typeof__(spu.voice[12].env_state))state_spu_get(in + at);
    at += 4;
    spu.voice[12].key_off =
        (__typeof__(spu.voice[12].key_off))state_spu_get(in + at);
    at += 4;
    spu.voice[12].delay_ticks =
        (__typeof__(spu.voice[12].delay_ticks))state_spu_get(in + at);
    at += 4;
    spu.voice[12].adsr_lo =
        (__typeof__(spu.voice[12].adsr_lo))state_spu_get(in + at);
    at += 4;
    spu.voice[12].adsr_hi =
        (__typeof__(spu.voice[12].adsr_hi))state_spu_get(in + at);
    at += 4;
    spu.voice[12].samples[0] =
        (__typeof__(spu.voice[12].samples[0]))state_spu_get(in + at);
    at += 4;
    spu.voice[12].samples[1] =
        (__typeof__(spu.voice[12].samples[1]))state_spu_get(in + at);
    at += 4;
    spu.voice[12].samples[2] =
        (__typeof__(spu.voice[12].samples[2]))state_spu_get(in + at);
    at += 4;
    spu.voice[12].samples[3] =
        (__typeof__(spu.voice[12].samples[3]))state_spu_get(in + at);
    at += 4;
    spu.voice[12].samples[4] =
        (__typeof__(spu.voice[12].samples[4]))state_spu_get(in + at);
    at += 4;
    spu.voice[12].samples[5] =
        (__typeof__(spu.voice[12].samples[5]))state_spu_get(in + at);
    at += 4;
    spu.voice[12].samples[6] =
        (__typeof__(spu.voice[12].samples[6]))state_spu_get(in + at);
    at += 4;
    spu.voice[12].samples[7] =
        (__typeof__(spu.voice[12].samples[7]))state_spu_get(in + at);
    at += 4;
    spu.voice[12].samples[8] =
        (__typeof__(spu.voice[12].samples[8]))state_spu_get(in + at);
    at += 4;
    spu.voice[12].samples[9] =
        (__typeof__(spu.voice[12].samples[9]))state_spu_get(in + at);
    at += 4;
    spu.voice[12].samples[10] =
        (__typeof__(spu.voice[12].samples[10]))state_spu_get(in + at);
    at += 4;
    spu.voice[12].samples[11] =
        (__typeof__(spu.voice[12].samples[11]))state_spu_get(in + at);
    at += 4;
    spu.voice[12].samples[12] =
        (__typeof__(spu.voice[12].samples[12]))state_spu_get(in + at);
    at += 4;
    spu.voice[12].samples[13] =
        (__typeof__(spu.voice[12].samples[13]))state_spu_get(in + at);
    at += 4;
    spu.voice[12].samples[14] =
        (__typeof__(spu.voice[12].samples[14]))state_spu_get(in + at);
    at += 4;
    spu.voice[12].samples[15] =
        (__typeof__(spu.voice[12].samples[15]))state_spu_get(in + at);
    at += 4;
    spu.voice[12].samples[16] =
        (__typeof__(spu.voice[12].samples[16]))state_spu_get(in + at);
    at += 4;
    spu.voice[12].samples[17] =
        (__typeof__(spu.voice[12].samples[17]))state_spu_get(in + at);
    at += 4;
    spu.voice[12].samples[18] =
        (__typeof__(spu.voice[12].samples[18]))state_spu_get(in + at);
    at += 4;
    spu.voice[12].samples[19] =
        (__typeof__(spu.voice[12].samples[19]))state_spu_get(in + at);
    at += 4;
    spu.voice[12].samples[20] =
        (__typeof__(spu.voice[12].samples[20]))state_spu_get(in + at);
    at += 4;
    spu.voice[12].samples[21] =
        (__typeof__(spu.voice[12].samples[21]))state_spu_get(in + at);
    at += 4;
    spu.voice[12].samples[22] =
        (__typeof__(spu.voice[12].samples[22]))state_spu_get(in + at);
    at += 4;
    spu.voice[12].samples[23] =
        (__typeof__(spu.voice[12].samples[23]))state_spu_get(in + at);
    at += 4;
    spu.voice[12].samples[24] =
        (__typeof__(spu.voice[12].samples[24]))state_spu_get(in + at);
    at += 4;
    spu.voice[12].samples[25] =
        (__typeof__(spu.voice[12].samples[25]))state_spu_get(in + at);
    at += 4;
    spu.voice[12].samples[26] =
        (__typeof__(spu.voice[12].samples[26]))state_spu_get(in + at);
    at += 4;
    spu.voice[12].samples[27] =
        (__typeof__(spu.voice[12].samples[27]))state_spu_get(in + at);
    at += 4;
    spu.voice[12].gwin[0] =
        (__typeof__(spu.voice[12].gwin[0]))state_spu_get(in + at);
    at += 4;
    spu.voice[12].gwin[1] =
        (__typeof__(spu.voice[12].gwin[1]))state_spu_get(in + at);
    at += 4;
    spu.voice[12].gwin[2] =
        (__typeof__(spu.voice[12].gwin[2]))state_spu_get(in + at);
    at += 4;
    spu.voice[12].gwin[3] =
        (__typeof__(spu.voice[12].gwin[3]))state_spu_get(in + at);
    at += 4;
    spu.voice[12].volume_current[0] =
        (__typeof__(spu.voice[12].volume_current[0]))state_spu_get(in + at);
    at += 4;
    spu.voice[12].volume_current[1] =
        (__typeof__(spu.voice[12].volume_current[1]))state_spu_get(in + at);
    at += 4;
    spu.voice[13].cur_addr =
        (__typeof__(spu.voice[13].cur_addr))state_spu_get(in + at);
    at += 4;
    spu.voice[13].repeat_addr =
        (__typeof__(spu.voice[13].repeat_addr))state_spu_get(in + at);
    at += 4;
    spu.voice[13].hist1 =
        (__typeof__(spu.voice[13].hist1))state_spu_get(in + at);
    at += 4;
    spu.voice[13].hist2 =
        (__typeof__(spu.voice[13].hist2))state_spu_get(in + at);
    at += 4;
    spu.voice[13].block_flags =
        (__typeof__(spu.voice[13].block_flags))state_spu_get(in + at);
    at += 4;
    spu.voice[13].sample_idx =
        (__typeof__(spu.voice[13].sample_idx))state_spu_get(in + at);
    at += 4;
    spu.voice[13].spos = (__typeof__(spu.voice[13].spos))state_spu_get(in + at);
    at += 4;
    spu.voice[13].sinc = (__typeof__(spu.voice[13].sinc))state_spu_get(in + at);
    at += 4;
    spu.voice[13].gpos = (__typeof__(spu.voice[13].gpos))state_spu_get(in + at);
    at += 4;
    spu.voice[13].active =
        (__typeof__(spu.voice[13].active))state_spu_get(in + at);
    at += 4;
    spu.voice[13].key_on_pending =
        (__typeof__(spu.voice[13].key_on_pending))state_spu_get(in + at);
    at += 4;
    spu.voice[13].needs_decode =
        (__typeof__(spu.voice[13].needs_decode))state_spu_get(in + at);
    at += 4;
    spu.voice[13].noise_mode =
        (__typeof__(spu.voice[13].noise_mode))state_spu_get(in + at);
    at += 4;
    spu.voice[13].env_vol =
        (__typeof__(spu.voice[13].env_vol))state_spu_get(in + at);
    at += 4;
    spu.voice[13].env_counter =
        (__typeof__(spu.voice[13].env_counter))state_spu_get(in + at);
    at += 4;
    spu.voice[13].env_state =
        (__typeof__(spu.voice[13].env_state))state_spu_get(in + at);
    at += 4;
    spu.voice[13].key_off =
        (__typeof__(spu.voice[13].key_off))state_spu_get(in + at);
    at += 4;
    spu.voice[13].delay_ticks =
        (__typeof__(spu.voice[13].delay_ticks))state_spu_get(in + at);
    at += 4;
    spu.voice[13].adsr_lo =
        (__typeof__(spu.voice[13].adsr_lo))state_spu_get(in + at);
    at += 4;
    spu.voice[13].adsr_hi =
        (__typeof__(spu.voice[13].adsr_hi))state_spu_get(in + at);
    at += 4;
    spu.voice[13].samples[0] =
        (__typeof__(spu.voice[13].samples[0]))state_spu_get(in + at);
    at += 4;
    spu.voice[13].samples[1] =
        (__typeof__(spu.voice[13].samples[1]))state_spu_get(in + at);
    at += 4;
    spu.voice[13].samples[2] =
        (__typeof__(spu.voice[13].samples[2]))state_spu_get(in + at);
    at += 4;
    spu.voice[13].samples[3] =
        (__typeof__(spu.voice[13].samples[3]))state_spu_get(in + at);
    at += 4;
    spu.voice[13].samples[4] =
        (__typeof__(spu.voice[13].samples[4]))state_spu_get(in + at);
    at += 4;
    spu.voice[13].samples[5] =
        (__typeof__(spu.voice[13].samples[5]))state_spu_get(in + at);
    at += 4;
    spu.voice[13].samples[6] =
        (__typeof__(spu.voice[13].samples[6]))state_spu_get(in + at);
    at += 4;
    spu.voice[13].samples[7] =
        (__typeof__(spu.voice[13].samples[7]))state_spu_get(in + at);
    at += 4;
    spu.voice[13].samples[8] =
        (__typeof__(spu.voice[13].samples[8]))state_spu_get(in + at);
    at += 4;
    spu.voice[13].samples[9] =
        (__typeof__(spu.voice[13].samples[9]))state_spu_get(in + at);
    at += 4;
    spu.voice[13].samples[10] =
        (__typeof__(spu.voice[13].samples[10]))state_spu_get(in + at);
    at += 4;
    spu.voice[13].samples[11] =
        (__typeof__(spu.voice[13].samples[11]))state_spu_get(in + at);
    at += 4;
    spu.voice[13].samples[12] =
        (__typeof__(spu.voice[13].samples[12]))state_spu_get(in + at);
    at += 4;
    spu.voice[13].samples[13] =
        (__typeof__(spu.voice[13].samples[13]))state_spu_get(in + at);
    at += 4;
    spu.voice[13].samples[14] =
        (__typeof__(spu.voice[13].samples[14]))state_spu_get(in + at);
    at += 4;
    spu.voice[13].samples[15] =
        (__typeof__(spu.voice[13].samples[15]))state_spu_get(in + at);
    at += 4;
    spu.voice[13].samples[16] =
        (__typeof__(spu.voice[13].samples[16]))state_spu_get(in + at);
    at += 4;
    spu.voice[13].samples[17] =
        (__typeof__(spu.voice[13].samples[17]))state_spu_get(in + at);
    at += 4;
    spu.voice[13].samples[18] =
        (__typeof__(spu.voice[13].samples[18]))state_spu_get(in + at);
    at += 4;
    spu.voice[13].samples[19] =
        (__typeof__(spu.voice[13].samples[19]))state_spu_get(in + at);
    at += 4;
    spu.voice[13].samples[20] =
        (__typeof__(spu.voice[13].samples[20]))state_spu_get(in + at);
    at += 4;
    spu.voice[13].samples[21] =
        (__typeof__(spu.voice[13].samples[21]))state_spu_get(in + at);
    at += 4;
    spu.voice[13].samples[22] =
        (__typeof__(spu.voice[13].samples[22]))state_spu_get(in + at);
    at += 4;
    spu.voice[13].samples[23] =
        (__typeof__(spu.voice[13].samples[23]))state_spu_get(in + at);
    at += 4;
    spu.voice[13].samples[24] =
        (__typeof__(spu.voice[13].samples[24]))state_spu_get(in + at);
    at += 4;
    spu.voice[13].samples[25] =
        (__typeof__(spu.voice[13].samples[25]))state_spu_get(in + at);
    at += 4;
    spu.voice[13].samples[26] =
        (__typeof__(spu.voice[13].samples[26]))state_spu_get(in + at);
    at += 4;
    spu.voice[13].samples[27] =
        (__typeof__(spu.voice[13].samples[27]))state_spu_get(in + at);
    at += 4;
    spu.voice[13].gwin[0] =
        (__typeof__(spu.voice[13].gwin[0]))state_spu_get(in + at);
    at += 4;
    spu.voice[13].gwin[1] =
        (__typeof__(spu.voice[13].gwin[1]))state_spu_get(in + at);
    at += 4;
    spu.voice[13].gwin[2] =
        (__typeof__(spu.voice[13].gwin[2]))state_spu_get(in + at);
    at += 4;
    spu.voice[13].gwin[3] =
        (__typeof__(spu.voice[13].gwin[3]))state_spu_get(in + at);
    at += 4;
    spu.voice[13].volume_current[0] =
        (__typeof__(spu.voice[13].volume_current[0]))state_spu_get(in + at);
    at += 4;
    spu.voice[13].volume_current[1] =
        (__typeof__(spu.voice[13].volume_current[1]))state_spu_get(in + at);
    at += 4;
    spu.voice[14].cur_addr =
        (__typeof__(spu.voice[14].cur_addr))state_spu_get(in + at);
    at += 4;
    spu.voice[14].repeat_addr =
        (__typeof__(spu.voice[14].repeat_addr))state_spu_get(in + at);
    at += 4;
    spu.voice[14].hist1 =
        (__typeof__(spu.voice[14].hist1))state_spu_get(in + at);
    at += 4;
    spu.voice[14].hist2 =
        (__typeof__(spu.voice[14].hist2))state_spu_get(in + at);
    at += 4;
    spu.voice[14].block_flags =
        (__typeof__(spu.voice[14].block_flags))state_spu_get(in + at);
    at += 4;
    spu.voice[14].sample_idx =
        (__typeof__(spu.voice[14].sample_idx))state_spu_get(in + at);
    at += 4;
    spu.voice[14].spos = (__typeof__(spu.voice[14].spos))state_spu_get(in + at);
    at += 4;
    spu.voice[14].sinc = (__typeof__(spu.voice[14].sinc))state_spu_get(in + at);
    at += 4;
    spu.voice[14].gpos = (__typeof__(spu.voice[14].gpos))state_spu_get(in + at);
    at += 4;
    spu.voice[14].active =
        (__typeof__(spu.voice[14].active))state_spu_get(in + at);
    at += 4;
    spu.voice[14].key_on_pending =
        (__typeof__(spu.voice[14].key_on_pending))state_spu_get(in + at);
    at += 4;
    spu.voice[14].needs_decode =
        (__typeof__(spu.voice[14].needs_decode))state_spu_get(in + at);
    at += 4;
    spu.voice[14].noise_mode =
        (__typeof__(spu.voice[14].noise_mode))state_spu_get(in + at);
    at += 4;
    spu.voice[14].env_vol =
        (__typeof__(spu.voice[14].env_vol))state_spu_get(in + at);
    at += 4;
    spu.voice[14].env_counter =
        (__typeof__(spu.voice[14].env_counter))state_spu_get(in + at);
    at += 4;
    spu.voice[14].env_state =
        (__typeof__(spu.voice[14].env_state))state_spu_get(in + at);
    at += 4;
    spu.voice[14].key_off =
        (__typeof__(spu.voice[14].key_off))state_spu_get(in + at);
    at += 4;
    spu.voice[14].delay_ticks =
        (__typeof__(spu.voice[14].delay_ticks))state_spu_get(in + at);
    at += 4;
    spu.voice[14].adsr_lo =
        (__typeof__(spu.voice[14].adsr_lo))state_spu_get(in + at);
    at += 4;
    spu.voice[14].adsr_hi =
        (__typeof__(spu.voice[14].adsr_hi))state_spu_get(in + at);
    at += 4;
    spu.voice[14].samples[0] =
        (__typeof__(spu.voice[14].samples[0]))state_spu_get(in + at);
    at += 4;
    spu.voice[14].samples[1] =
        (__typeof__(spu.voice[14].samples[1]))state_spu_get(in + at);
    at += 4;
    spu.voice[14].samples[2] =
        (__typeof__(spu.voice[14].samples[2]))state_spu_get(in + at);
    at += 4;
    spu.voice[14].samples[3] =
        (__typeof__(spu.voice[14].samples[3]))state_spu_get(in + at);
    at += 4;
    spu.voice[14].samples[4] =
        (__typeof__(spu.voice[14].samples[4]))state_spu_get(in + at);
    at += 4;
    spu.voice[14].samples[5] =
        (__typeof__(spu.voice[14].samples[5]))state_spu_get(in + at);
    at += 4;
    spu.voice[14].samples[6] =
        (__typeof__(spu.voice[14].samples[6]))state_spu_get(in + at);
    at += 4;
    spu.voice[14].samples[7] =
        (__typeof__(spu.voice[14].samples[7]))state_spu_get(in + at);
    at += 4;
    spu.voice[14].samples[8] =
        (__typeof__(spu.voice[14].samples[8]))state_spu_get(in + at);
    at += 4;
    spu.voice[14].samples[9] =
        (__typeof__(spu.voice[14].samples[9]))state_spu_get(in + at);
    at += 4;
    spu.voice[14].samples[10] =
        (__typeof__(spu.voice[14].samples[10]))state_spu_get(in + at);
    at += 4;
    spu.voice[14].samples[11] =
        (__typeof__(spu.voice[14].samples[11]))state_spu_get(in + at);
    at += 4;
    spu.voice[14].samples[12] =
        (__typeof__(spu.voice[14].samples[12]))state_spu_get(in + at);
    at += 4;
    spu.voice[14].samples[13] =
        (__typeof__(spu.voice[14].samples[13]))state_spu_get(in + at);
    at += 4;
    spu.voice[14].samples[14] =
        (__typeof__(spu.voice[14].samples[14]))state_spu_get(in + at);
    at += 4;
    spu.voice[14].samples[15] =
        (__typeof__(spu.voice[14].samples[15]))state_spu_get(in + at);
    at += 4;
    spu.voice[14].samples[16] =
        (__typeof__(spu.voice[14].samples[16]))state_spu_get(in + at);
    at += 4;
    spu.voice[14].samples[17] =
        (__typeof__(spu.voice[14].samples[17]))state_spu_get(in + at);
    at += 4;
    spu.voice[14].samples[18] =
        (__typeof__(spu.voice[14].samples[18]))state_spu_get(in + at);
    at += 4;
    spu.voice[14].samples[19] =
        (__typeof__(spu.voice[14].samples[19]))state_spu_get(in + at);
    at += 4;
    spu.voice[14].samples[20] =
        (__typeof__(spu.voice[14].samples[20]))state_spu_get(in + at);
    at += 4;
    spu.voice[14].samples[21] =
        (__typeof__(spu.voice[14].samples[21]))state_spu_get(in + at);
    at += 4;
    spu.voice[14].samples[22] =
        (__typeof__(spu.voice[14].samples[22]))state_spu_get(in + at);
    at += 4;
    spu.voice[14].samples[23] =
        (__typeof__(spu.voice[14].samples[23]))state_spu_get(in + at);
    at += 4;
    spu.voice[14].samples[24] =
        (__typeof__(spu.voice[14].samples[24]))state_spu_get(in + at);
    at += 4;
    spu.voice[14].samples[25] =
        (__typeof__(spu.voice[14].samples[25]))state_spu_get(in + at);
    at += 4;
    spu.voice[14].samples[26] =
        (__typeof__(spu.voice[14].samples[26]))state_spu_get(in + at);
    at += 4;
    spu.voice[14].samples[27] =
        (__typeof__(spu.voice[14].samples[27]))state_spu_get(in + at);
    at += 4;
    spu.voice[14].gwin[0] =
        (__typeof__(spu.voice[14].gwin[0]))state_spu_get(in + at);
    at += 4;
    spu.voice[14].gwin[1] =
        (__typeof__(spu.voice[14].gwin[1]))state_spu_get(in + at);
    at += 4;
    spu.voice[14].gwin[2] =
        (__typeof__(spu.voice[14].gwin[2]))state_spu_get(in + at);
    at += 4;
    spu.voice[14].gwin[3] =
        (__typeof__(spu.voice[14].gwin[3]))state_spu_get(in + at);
    at += 4;
    spu.voice[14].volume_current[0] =
        (__typeof__(spu.voice[14].volume_current[0]))state_spu_get(in + at);
    at += 4;
    spu.voice[14].volume_current[1] =
        (__typeof__(spu.voice[14].volume_current[1]))state_spu_get(in + at);
    at += 4;
    spu.voice[15].cur_addr =
        (__typeof__(spu.voice[15].cur_addr))state_spu_get(in + at);
    at += 4;
    spu.voice[15].repeat_addr =
        (__typeof__(spu.voice[15].repeat_addr))state_spu_get(in + at);
    at += 4;
    spu.voice[15].hist1 =
        (__typeof__(spu.voice[15].hist1))state_spu_get(in + at);
    at += 4;
    spu.voice[15].hist2 =
        (__typeof__(spu.voice[15].hist2))state_spu_get(in + at);
    at += 4;
    spu.voice[15].block_flags =
        (__typeof__(spu.voice[15].block_flags))state_spu_get(in + at);
    at += 4;
    spu.voice[15].sample_idx =
        (__typeof__(spu.voice[15].sample_idx))state_spu_get(in + at);
    at += 4;
    spu.voice[15].spos = (__typeof__(spu.voice[15].spos))state_spu_get(in + at);
    at += 4;
    spu.voice[15].sinc = (__typeof__(spu.voice[15].sinc))state_spu_get(in + at);
    at += 4;
    spu.voice[15].gpos = (__typeof__(spu.voice[15].gpos))state_spu_get(in + at);
    at += 4;
    spu.voice[15].active =
        (__typeof__(spu.voice[15].active))state_spu_get(in + at);
    at += 4;
    spu.voice[15].key_on_pending =
        (__typeof__(spu.voice[15].key_on_pending))state_spu_get(in + at);
    at += 4;
    spu.voice[15].needs_decode =
        (__typeof__(spu.voice[15].needs_decode))state_spu_get(in + at);
    at += 4;
    spu.voice[15].noise_mode =
        (__typeof__(spu.voice[15].noise_mode))state_spu_get(in + at);
    at += 4;
    spu.voice[15].env_vol =
        (__typeof__(spu.voice[15].env_vol))state_spu_get(in + at);
    at += 4;
    spu.voice[15].env_counter =
        (__typeof__(spu.voice[15].env_counter))state_spu_get(in + at);
    at += 4;
    spu.voice[15].env_state =
        (__typeof__(spu.voice[15].env_state))state_spu_get(in + at);
    at += 4;
    spu.voice[15].key_off =
        (__typeof__(spu.voice[15].key_off))state_spu_get(in + at);
    at += 4;
    spu.voice[15].delay_ticks =
        (__typeof__(spu.voice[15].delay_ticks))state_spu_get(in + at);
    at += 4;
    spu.voice[15].adsr_lo =
        (__typeof__(spu.voice[15].adsr_lo))state_spu_get(in + at);
    at += 4;
    spu.voice[15].adsr_hi =
        (__typeof__(spu.voice[15].adsr_hi))state_spu_get(in + at);
    at += 4;
    spu.voice[15].samples[0] =
        (__typeof__(spu.voice[15].samples[0]))state_spu_get(in + at);
    at += 4;
    spu.voice[15].samples[1] =
        (__typeof__(spu.voice[15].samples[1]))state_spu_get(in + at);
    at += 4;
    spu.voice[15].samples[2] =
        (__typeof__(spu.voice[15].samples[2]))state_spu_get(in + at);
    at += 4;
    spu.voice[15].samples[3] =
        (__typeof__(spu.voice[15].samples[3]))state_spu_get(in + at);
    at += 4;
    spu.voice[15].samples[4] =
        (__typeof__(spu.voice[15].samples[4]))state_spu_get(in + at);
    at += 4;
    spu.voice[15].samples[5] =
        (__typeof__(spu.voice[15].samples[5]))state_spu_get(in + at);
    at += 4;
    spu.voice[15].samples[6] =
        (__typeof__(spu.voice[15].samples[6]))state_spu_get(in + at);
    at += 4;
    spu.voice[15].samples[7] =
        (__typeof__(spu.voice[15].samples[7]))state_spu_get(in + at);
    at += 4;
    spu.voice[15].samples[8] =
        (__typeof__(spu.voice[15].samples[8]))state_spu_get(in + at);
    at += 4;
    spu.voice[15].samples[9] =
        (__typeof__(spu.voice[15].samples[9]))state_spu_get(in + at);
    at += 4;
    spu.voice[15].samples[10] =
        (__typeof__(spu.voice[15].samples[10]))state_spu_get(in + at);
    at += 4;
    spu.voice[15].samples[11] =
        (__typeof__(spu.voice[15].samples[11]))state_spu_get(in + at);
    at += 4;
    spu.voice[15].samples[12] =
        (__typeof__(spu.voice[15].samples[12]))state_spu_get(in + at);
    at += 4;
    spu.voice[15].samples[13] =
        (__typeof__(spu.voice[15].samples[13]))state_spu_get(in + at);
    at += 4;
    spu.voice[15].samples[14] =
        (__typeof__(spu.voice[15].samples[14]))state_spu_get(in + at);
    at += 4;
    spu.voice[15].samples[15] =
        (__typeof__(spu.voice[15].samples[15]))state_spu_get(in + at);
    at += 4;
    spu.voice[15].samples[16] =
        (__typeof__(spu.voice[15].samples[16]))state_spu_get(in + at);
    at += 4;
    spu.voice[15].samples[17] =
        (__typeof__(spu.voice[15].samples[17]))state_spu_get(in + at);
    at += 4;
    spu.voice[15].samples[18] =
        (__typeof__(spu.voice[15].samples[18]))state_spu_get(in + at);
    at += 4;
    spu.voice[15].samples[19] =
        (__typeof__(spu.voice[15].samples[19]))state_spu_get(in + at);
    at += 4;
    spu.voice[15].samples[20] =
        (__typeof__(spu.voice[15].samples[20]))state_spu_get(in + at);
    at += 4;
    spu.voice[15].samples[21] =
        (__typeof__(spu.voice[15].samples[21]))state_spu_get(in + at);
    at += 4;
    spu.voice[15].samples[22] =
        (__typeof__(spu.voice[15].samples[22]))state_spu_get(in + at);
    at += 4;
    spu.voice[15].samples[23] =
        (__typeof__(spu.voice[15].samples[23]))state_spu_get(in + at);
    at += 4;
    spu.voice[15].samples[24] =
        (__typeof__(spu.voice[15].samples[24]))state_spu_get(in + at);
    at += 4;
    spu.voice[15].samples[25] =
        (__typeof__(spu.voice[15].samples[25]))state_spu_get(in + at);
    at += 4;
    spu.voice[15].samples[26] =
        (__typeof__(spu.voice[15].samples[26]))state_spu_get(in + at);
    at += 4;
    spu.voice[15].samples[27] =
        (__typeof__(spu.voice[15].samples[27]))state_spu_get(in + at);
    at += 4;
    spu.voice[15].gwin[0] =
        (__typeof__(spu.voice[15].gwin[0]))state_spu_get(in + at);
    at += 4;
    spu.voice[15].gwin[1] =
        (__typeof__(spu.voice[15].gwin[1]))state_spu_get(in + at);
    at += 4;
    spu.voice[15].gwin[2] =
        (__typeof__(spu.voice[15].gwin[2]))state_spu_get(in + at);
    at += 4;
    spu.voice[15].gwin[3] =
        (__typeof__(spu.voice[15].gwin[3]))state_spu_get(in + at);
    at += 4;
    spu.voice[15].volume_current[0] =
        (__typeof__(spu.voice[15].volume_current[0]))state_spu_get(in + at);
    at += 4;
    spu.voice[15].volume_current[1] =
        (__typeof__(spu.voice[15].volume_current[1]))state_spu_get(in + at);
    at += 4;
    spu.voice[16].cur_addr =
        (__typeof__(spu.voice[16].cur_addr))state_spu_get(in + at);
    at += 4;
    spu.voice[16].repeat_addr =
        (__typeof__(spu.voice[16].repeat_addr))state_spu_get(in + at);
    at += 4;
    spu.voice[16].hist1 =
        (__typeof__(spu.voice[16].hist1))state_spu_get(in + at);
    at += 4;
    spu.voice[16].hist2 =
        (__typeof__(spu.voice[16].hist2))state_spu_get(in + at);
    at += 4;
    spu.voice[16].block_flags =
        (__typeof__(spu.voice[16].block_flags))state_spu_get(in + at);
    at += 4;
    spu.voice[16].sample_idx =
        (__typeof__(spu.voice[16].sample_idx))state_spu_get(in + at);
    at += 4;
    spu.voice[16].spos = (__typeof__(spu.voice[16].spos))state_spu_get(in + at);
    at += 4;
    spu.voice[16].sinc = (__typeof__(spu.voice[16].sinc))state_spu_get(in + at);
    at += 4;
    spu.voice[16].gpos = (__typeof__(spu.voice[16].gpos))state_spu_get(in + at);
    at += 4;
    spu.voice[16].active =
        (__typeof__(spu.voice[16].active))state_spu_get(in + at);
    at += 4;
    spu.voice[16].key_on_pending =
        (__typeof__(spu.voice[16].key_on_pending))state_spu_get(in + at);
    at += 4;
    spu.voice[16].needs_decode =
        (__typeof__(spu.voice[16].needs_decode))state_spu_get(in + at);
    at += 4;
    spu.voice[16].noise_mode =
        (__typeof__(spu.voice[16].noise_mode))state_spu_get(in + at);
    at += 4;
    spu.voice[16].env_vol =
        (__typeof__(spu.voice[16].env_vol))state_spu_get(in + at);
    at += 4;
    spu.voice[16].env_counter =
        (__typeof__(spu.voice[16].env_counter))state_spu_get(in + at);
    at += 4;
    spu.voice[16].env_state =
        (__typeof__(spu.voice[16].env_state))state_spu_get(in + at);
    at += 4;
    spu.voice[16].key_off =
        (__typeof__(spu.voice[16].key_off))state_spu_get(in + at);
    at += 4;
    spu.voice[16].delay_ticks =
        (__typeof__(spu.voice[16].delay_ticks))state_spu_get(in + at);
    at += 4;
    spu.voice[16].adsr_lo =
        (__typeof__(spu.voice[16].adsr_lo))state_spu_get(in + at);
    at += 4;
    spu.voice[16].adsr_hi =
        (__typeof__(spu.voice[16].adsr_hi))state_spu_get(in + at);
    at += 4;
    spu.voice[16].samples[0] =
        (__typeof__(spu.voice[16].samples[0]))state_spu_get(in + at);
    at += 4;
    spu.voice[16].samples[1] =
        (__typeof__(spu.voice[16].samples[1]))state_spu_get(in + at);
    at += 4;
    spu.voice[16].samples[2] =
        (__typeof__(spu.voice[16].samples[2]))state_spu_get(in + at);
    at += 4;
    spu.voice[16].samples[3] =
        (__typeof__(spu.voice[16].samples[3]))state_spu_get(in + at);
    at += 4;
    spu.voice[16].samples[4] =
        (__typeof__(spu.voice[16].samples[4]))state_spu_get(in + at);
    at += 4;
    spu.voice[16].samples[5] =
        (__typeof__(spu.voice[16].samples[5]))state_spu_get(in + at);
    at += 4;
    spu.voice[16].samples[6] =
        (__typeof__(spu.voice[16].samples[6]))state_spu_get(in + at);
    at += 4;
    spu.voice[16].samples[7] =
        (__typeof__(spu.voice[16].samples[7]))state_spu_get(in + at);
    at += 4;
    spu.voice[16].samples[8] =
        (__typeof__(spu.voice[16].samples[8]))state_spu_get(in + at);
    at += 4;
    spu.voice[16].samples[9] =
        (__typeof__(spu.voice[16].samples[9]))state_spu_get(in + at);
    at += 4;
    spu.voice[16].samples[10] =
        (__typeof__(spu.voice[16].samples[10]))state_spu_get(in + at);
    at += 4;
    spu.voice[16].samples[11] =
        (__typeof__(spu.voice[16].samples[11]))state_spu_get(in + at);
    at += 4;
    spu.voice[16].samples[12] =
        (__typeof__(spu.voice[16].samples[12]))state_spu_get(in + at);
    at += 4;
    spu.voice[16].samples[13] =
        (__typeof__(spu.voice[16].samples[13]))state_spu_get(in + at);
    at += 4;
    spu.voice[16].samples[14] =
        (__typeof__(spu.voice[16].samples[14]))state_spu_get(in + at);
    at += 4;
    spu.voice[16].samples[15] =
        (__typeof__(spu.voice[16].samples[15]))state_spu_get(in + at);
    at += 4;
    spu.voice[16].samples[16] =
        (__typeof__(spu.voice[16].samples[16]))state_spu_get(in + at);
    at += 4;
    spu.voice[16].samples[17] =
        (__typeof__(spu.voice[16].samples[17]))state_spu_get(in + at);
    at += 4;
    spu.voice[16].samples[18] =
        (__typeof__(spu.voice[16].samples[18]))state_spu_get(in + at);
    at += 4;
    spu.voice[16].samples[19] =
        (__typeof__(spu.voice[16].samples[19]))state_spu_get(in + at);
    at += 4;
    spu.voice[16].samples[20] =
        (__typeof__(spu.voice[16].samples[20]))state_spu_get(in + at);
    at += 4;
    spu.voice[16].samples[21] =
        (__typeof__(spu.voice[16].samples[21]))state_spu_get(in + at);
    at += 4;
    spu.voice[16].samples[22] =
        (__typeof__(spu.voice[16].samples[22]))state_spu_get(in + at);
    at += 4;
    spu.voice[16].samples[23] =
        (__typeof__(spu.voice[16].samples[23]))state_spu_get(in + at);
    at += 4;
    spu.voice[16].samples[24] =
        (__typeof__(spu.voice[16].samples[24]))state_spu_get(in + at);
    at += 4;
    spu.voice[16].samples[25] =
        (__typeof__(spu.voice[16].samples[25]))state_spu_get(in + at);
    at += 4;
    spu.voice[16].samples[26] =
        (__typeof__(spu.voice[16].samples[26]))state_spu_get(in + at);
    at += 4;
    spu.voice[16].samples[27] =
        (__typeof__(spu.voice[16].samples[27]))state_spu_get(in + at);
    at += 4;
    spu.voice[16].gwin[0] =
        (__typeof__(spu.voice[16].gwin[0]))state_spu_get(in + at);
    at += 4;
    spu.voice[16].gwin[1] =
        (__typeof__(spu.voice[16].gwin[1]))state_spu_get(in + at);
    at += 4;
    spu.voice[16].gwin[2] =
        (__typeof__(spu.voice[16].gwin[2]))state_spu_get(in + at);
    at += 4;
    spu.voice[16].gwin[3] =
        (__typeof__(spu.voice[16].gwin[3]))state_spu_get(in + at);
    at += 4;
    spu.voice[16].volume_current[0] =
        (__typeof__(spu.voice[16].volume_current[0]))state_spu_get(in + at);
    at += 4;
    spu.voice[16].volume_current[1] =
        (__typeof__(spu.voice[16].volume_current[1]))state_spu_get(in + at);
    at += 4;
    spu.voice[17].cur_addr =
        (__typeof__(spu.voice[17].cur_addr))state_spu_get(in + at);
    at += 4;
    spu.voice[17].repeat_addr =
        (__typeof__(spu.voice[17].repeat_addr))state_spu_get(in + at);
    at += 4;
    spu.voice[17].hist1 =
        (__typeof__(spu.voice[17].hist1))state_spu_get(in + at);
    at += 4;
    spu.voice[17].hist2 =
        (__typeof__(spu.voice[17].hist2))state_spu_get(in + at);
    at += 4;
    spu.voice[17].block_flags =
        (__typeof__(spu.voice[17].block_flags))state_spu_get(in + at);
    at += 4;
    spu.voice[17].sample_idx =
        (__typeof__(spu.voice[17].sample_idx))state_spu_get(in + at);
    at += 4;
    spu.voice[17].spos = (__typeof__(spu.voice[17].spos))state_spu_get(in + at);
    at += 4;
    spu.voice[17].sinc = (__typeof__(spu.voice[17].sinc))state_spu_get(in + at);
    at += 4;
    spu.voice[17].gpos = (__typeof__(spu.voice[17].gpos))state_spu_get(in + at);
    at += 4;
    spu.voice[17].active =
        (__typeof__(spu.voice[17].active))state_spu_get(in + at);
    at += 4;
    spu.voice[17].key_on_pending =
        (__typeof__(spu.voice[17].key_on_pending))state_spu_get(in + at);
    at += 4;
    spu.voice[17].needs_decode =
        (__typeof__(spu.voice[17].needs_decode))state_spu_get(in + at);
    at += 4;
    spu.voice[17].noise_mode =
        (__typeof__(spu.voice[17].noise_mode))state_spu_get(in + at);
    at += 4;
    spu.voice[17].env_vol =
        (__typeof__(spu.voice[17].env_vol))state_spu_get(in + at);
    at += 4;
    spu.voice[17].env_counter =
        (__typeof__(spu.voice[17].env_counter))state_spu_get(in + at);
    at += 4;
    spu.voice[17].env_state =
        (__typeof__(spu.voice[17].env_state))state_spu_get(in + at);
    at += 4;
    spu.voice[17].key_off =
        (__typeof__(spu.voice[17].key_off))state_spu_get(in + at);
    at += 4;
    spu.voice[17].delay_ticks =
        (__typeof__(spu.voice[17].delay_ticks))state_spu_get(in + at);
    at += 4;
    spu.voice[17].adsr_lo =
        (__typeof__(spu.voice[17].adsr_lo))state_spu_get(in + at);
    at += 4;
    spu.voice[17].adsr_hi =
        (__typeof__(spu.voice[17].adsr_hi))state_spu_get(in + at);
    at += 4;
    spu.voice[17].samples[0] =
        (__typeof__(spu.voice[17].samples[0]))state_spu_get(in + at);
    at += 4;
    spu.voice[17].samples[1] =
        (__typeof__(spu.voice[17].samples[1]))state_spu_get(in + at);
    at += 4;
    spu.voice[17].samples[2] =
        (__typeof__(spu.voice[17].samples[2]))state_spu_get(in + at);
    at += 4;
    spu.voice[17].samples[3] =
        (__typeof__(spu.voice[17].samples[3]))state_spu_get(in + at);
    at += 4;
    spu.voice[17].samples[4] =
        (__typeof__(spu.voice[17].samples[4]))state_spu_get(in + at);
    at += 4;
    spu.voice[17].samples[5] =
        (__typeof__(spu.voice[17].samples[5]))state_spu_get(in + at);
    at += 4;
    spu.voice[17].samples[6] =
        (__typeof__(spu.voice[17].samples[6]))state_spu_get(in + at);
    at += 4;
    spu.voice[17].samples[7] =
        (__typeof__(spu.voice[17].samples[7]))state_spu_get(in + at);
    at += 4;
    spu.voice[17].samples[8] =
        (__typeof__(spu.voice[17].samples[8]))state_spu_get(in + at);
    at += 4;
    spu.voice[17].samples[9] =
        (__typeof__(spu.voice[17].samples[9]))state_spu_get(in + at);
    at += 4;
    spu.voice[17].samples[10] =
        (__typeof__(spu.voice[17].samples[10]))state_spu_get(in + at);
    at += 4;
    spu.voice[17].samples[11] =
        (__typeof__(spu.voice[17].samples[11]))state_spu_get(in + at);
    at += 4;
    spu.voice[17].samples[12] =
        (__typeof__(spu.voice[17].samples[12]))state_spu_get(in + at);
    at += 4;
    spu.voice[17].samples[13] =
        (__typeof__(spu.voice[17].samples[13]))state_spu_get(in + at);
    at += 4;
    spu.voice[17].samples[14] =
        (__typeof__(spu.voice[17].samples[14]))state_spu_get(in + at);
    at += 4;
    spu.voice[17].samples[15] =
        (__typeof__(spu.voice[17].samples[15]))state_spu_get(in + at);
    at += 4;
    spu.voice[17].samples[16] =
        (__typeof__(spu.voice[17].samples[16]))state_spu_get(in + at);
    at += 4;
    spu.voice[17].samples[17] =
        (__typeof__(spu.voice[17].samples[17]))state_spu_get(in + at);
    at += 4;
    spu.voice[17].samples[18] =
        (__typeof__(spu.voice[17].samples[18]))state_spu_get(in + at);
    at += 4;
    spu.voice[17].samples[19] =
        (__typeof__(spu.voice[17].samples[19]))state_spu_get(in + at);
    at += 4;
    spu.voice[17].samples[20] =
        (__typeof__(spu.voice[17].samples[20]))state_spu_get(in + at);
    at += 4;
    spu.voice[17].samples[21] =
        (__typeof__(spu.voice[17].samples[21]))state_spu_get(in + at);
    at += 4;
    spu.voice[17].samples[22] =
        (__typeof__(spu.voice[17].samples[22]))state_spu_get(in + at);
    at += 4;
    spu.voice[17].samples[23] =
        (__typeof__(spu.voice[17].samples[23]))state_spu_get(in + at);
    at += 4;
    spu.voice[17].samples[24] =
        (__typeof__(spu.voice[17].samples[24]))state_spu_get(in + at);
    at += 4;
    spu.voice[17].samples[25] =
        (__typeof__(spu.voice[17].samples[25]))state_spu_get(in + at);
    at += 4;
    spu.voice[17].samples[26] =
        (__typeof__(spu.voice[17].samples[26]))state_spu_get(in + at);
    at += 4;
    spu.voice[17].samples[27] =
        (__typeof__(spu.voice[17].samples[27]))state_spu_get(in + at);
    at += 4;
    spu.voice[17].gwin[0] =
        (__typeof__(spu.voice[17].gwin[0]))state_spu_get(in + at);
    at += 4;
    spu.voice[17].gwin[1] =
        (__typeof__(spu.voice[17].gwin[1]))state_spu_get(in + at);
    at += 4;
    spu.voice[17].gwin[2] =
        (__typeof__(spu.voice[17].gwin[2]))state_spu_get(in + at);
    at += 4;
    spu.voice[17].gwin[3] =
        (__typeof__(spu.voice[17].gwin[3]))state_spu_get(in + at);
    at += 4;
    spu.voice[17].volume_current[0] =
        (__typeof__(spu.voice[17].volume_current[0]))state_spu_get(in + at);
    at += 4;
    spu.voice[17].volume_current[1] =
        (__typeof__(spu.voice[17].volume_current[1]))state_spu_get(in + at);
    at += 4;
    spu.voice[18].cur_addr =
        (__typeof__(spu.voice[18].cur_addr))state_spu_get(in + at);
    at += 4;
    spu.voice[18].repeat_addr =
        (__typeof__(spu.voice[18].repeat_addr))state_spu_get(in + at);
    at += 4;
    spu.voice[18].hist1 =
        (__typeof__(spu.voice[18].hist1))state_spu_get(in + at);
    at += 4;
    spu.voice[18].hist2 =
        (__typeof__(spu.voice[18].hist2))state_spu_get(in + at);
    at += 4;
    spu.voice[18].block_flags =
        (__typeof__(spu.voice[18].block_flags))state_spu_get(in + at);
    at += 4;
    spu.voice[18].sample_idx =
        (__typeof__(spu.voice[18].sample_idx))state_spu_get(in + at);
    at += 4;
    spu.voice[18].spos = (__typeof__(spu.voice[18].spos))state_spu_get(in + at);
    at += 4;
    spu.voice[18].sinc = (__typeof__(spu.voice[18].sinc))state_spu_get(in + at);
    at += 4;
    spu.voice[18].gpos = (__typeof__(spu.voice[18].gpos))state_spu_get(in + at);
    at += 4;
    spu.voice[18].active =
        (__typeof__(spu.voice[18].active))state_spu_get(in + at);
    at += 4;
    spu.voice[18].key_on_pending =
        (__typeof__(spu.voice[18].key_on_pending))state_spu_get(in + at);
    at += 4;
    spu.voice[18].needs_decode =
        (__typeof__(spu.voice[18].needs_decode))state_spu_get(in + at);
    at += 4;
    spu.voice[18].noise_mode =
        (__typeof__(spu.voice[18].noise_mode))state_spu_get(in + at);
    at += 4;
    spu.voice[18].env_vol =
        (__typeof__(spu.voice[18].env_vol))state_spu_get(in + at);
    at += 4;
    spu.voice[18].env_counter =
        (__typeof__(spu.voice[18].env_counter))state_spu_get(in + at);
    at += 4;
    spu.voice[18].env_state =
        (__typeof__(spu.voice[18].env_state))state_spu_get(in + at);
    at += 4;
    spu.voice[18].key_off =
        (__typeof__(spu.voice[18].key_off))state_spu_get(in + at);
    at += 4;
    spu.voice[18].delay_ticks =
        (__typeof__(spu.voice[18].delay_ticks))state_spu_get(in + at);
    at += 4;
    spu.voice[18].adsr_lo =
        (__typeof__(spu.voice[18].adsr_lo))state_spu_get(in + at);
    at += 4;
    spu.voice[18].adsr_hi =
        (__typeof__(spu.voice[18].adsr_hi))state_spu_get(in + at);
    at += 4;
    spu.voice[18].samples[0] =
        (__typeof__(spu.voice[18].samples[0]))state_spu_get(in + at);
    at += 4;
    spu.voice[18].samples[1] =
        (__typeof__(spu.voice[18].samples[1]))state_spu_get(in + at);
    at += 4;
    spu.voice[18].samples[2] =
        (__typeof__(spu.voice[18].samples[2]))state_spu_get(in + at);
    at += 4;
    spu.voice[18].samples[3] =
        (__typeof__(spu.voice[18].samples[3]))state_spu_get(in + at);
    at += 4;
    spu.voice[18].samples[4] =
        (__typeof__(spu.voice[18].samples[4]))state_spu_get(in + at);
    at += 4;
    spu.voice[18].samples[5] =
        (__typeof__(spu.voice[18].samples[5]))state_spu_get(in + at);
    at += 4;
    spu.voice[18].samples[6] =
        (__typeof__(spu.voice[18].samples[6]))state_spu_get(in + at);
    at += 4;
    spu.voice[18].samples[7] =
        (__typeof__(spu.voice[18].samples[7]))state_spu_get(in + at);
    at += 4;
    spu.voice[18].samples[8] =
        (__typeof__(spu.voice[18].samples[8]))state_spu_get(in + at);
    at += 4;
    spu.voice[18].samples[9] =
        (__typeof__(spu.voice[18].samples[9]))state_spu_get(in + at);
    at += 4;
    spu.voice[18].samples[10] =
        (__typeof__(spu.voice[18].samples[10]))state_spu_get(in + at);
    at += 4;
    spu.voice[18].samples[11] =
        (__typeof__(spu.voice[18].samples[11]))state_spu_get(in + at);
    at += 4;
    spu.voice[18].samples[12] =
        (__typeof__(spu.voice[18].samples[12]))state_spu_get(in + at);
    at += 4;
    spu.voice[18].samples[13] =
        (__typeof__(spu.voice[18].samples[13]))state_spu_get(in + at);
    at += 4;
    spu.voice[18].samples[14] =
        (__typeof__(spu.voice[18].samples[14]))state_spu_get(in + at);
    at += 4;
    spu.voice[18].samples[15] =
        (__typeof__(spu.voice[18].samples[15]))state_spu_get(in + at);
    at += 4;
    spu.voice[18].samples[16] =
        (__typeof__(spu.voice[18].samples[16]))state_spu_get(in + at);
    at += 4;
    spu.voice[18].samples[17] =
        (__typeof__(spu.voice[18].samples[17]))state_spu_get(in + at);
    at += 4;
    spu.voice[18].samples[18] =
        (__typeof__(spu.voice[18].samples[18]))state_spu_get(in + at);
    at += 4;
    spu.voice[18].samples[19] =
        (__typeof__(spu.voice[18].samples[19]))state_spu_get(in + at);
    at += 4;
    spu.voice[18].samples[20] =
        (__typeof__(spu.voice[18].samples[20]))state_spu_get(in + at);
    at += 4;
    spu.voice[18].samples[21] =
        (__typeof__(spu.voice[18].samples[21]))state_spu_get(in + at);
    at += 4;
    spu.voice[18].samples[22] =
        (__typeof__(spu.voice[18].samples[22]))state_spu_get(in + at);
    at += 4;
    spu.voice[18].samples[23] =
        (__typeof__(spu.voice[18].samples[23]))state_spu_get(in + at);
    at += 4;
    spu.voice[18].samples[24] =
        (__typeof__(spu.voice[18].samples[24]))state_spu_get(in + at);
    at += 4;
    spu.voice[18].samples[25] =
        (__typeof__(spu.voice[18].samples[25]))state_spu_get(in + at);
    at += 4;
    spu.voice[18].samples[26] =
        (__typeof__(spu.voice[18].samples[26]))state_spu_get(in + at);
    at += 4;
    spu.voice[18].samples[27] =
        (__typeof__(spu.voice[18].samples[27]))state_spu_get(in + at);
    at += 4;
    spu.voice[18].gwin[0] =
        (__typeof__(spu.voice[18].gwin[0]))state_spu_get(in + at);
    at += 4;
    spu.voice[18].gwin[1] =
        (__typeof__(spu.voice[18].gwin[1]))state_spu_get(in + at);
    at += 4;
    spu.voice[18].gwin[2] =
        (__typeof__(spu.voice[18].gwin[2]))state_spu_get(in + at);
    at += 4;
    spu.voice[18].gwin[3] =
        (__typeof__(spu.voice[18].gwin[3]))state_spu_get(in + at);
    at += 4;
    spu.voice[18].volume_current[0] =
        (__typeof__(spu.voice[18].volume_current[0]))state_spu_get(in + at);
    at += 4;
    spu.voice[18].volume_current[1] =
        (__typeof__(spu.voice[18].volume_current[1]))state_spu_get(in + at);
    at += 4;
    spu.voice[19].cur_addr =
        (__typeof__(spu.voice[19].cur_addr))state_spu_get(in + at);
    at += 4;
    spu.voice[19].repeat_addr =
        (__typeof__(spu.voice[19].repeat_addr))state_spu_get(in + at);
    at += 4;
    spu.voice[19].hist1 =
        (__typeof__(spu.voice[19].hist1))state_spu_get(in + at);
    at += 4;
    spu.voice[19].hist2 =
        (__typeof__(spu.voice[19].hist2))state_spu_get(in + at);
    at += 4;
    spu.voice[19].block_flags =
        (__typeof__(spu.voice[19].block_flags))state_spu_get(in + at);
    at += 4;
    spu.voice[19].sample_idx =
        (__typeof__(spu.voice[19].sample_idx))state_spu_get(in + at);
    at += 4;
    spu.voice[19].spos = (__typeof__(spu.voice[19].spos))state_spu_get(in + at);
    at += 4;
    spu.voice[19].sinc = (__typeof__(spu.voice[19].sinc))state_spu_get(in + at);
    at += 4;
    spu.voice[19].gpos = (__typeof__(spu.voice[19].gpos))state_spu_get(in + at);
    at += 4;
    spu.voice[19].active =
        (__typeof__(spu.voice[19].active))state_spu_get(in + at);
    at += 4;
    spu.voice[19].key_on_pending =
        (__typeof__(spu.voice[19].key_on_pending))state_spu_get(in + at);
    at += 4;
    spu.voice[19].needs_decode =
        (__typeof__(spu.voice[19].needs_decode))state_spu_get(in + at);
    at += 4;
    spu.voice[19].noise_mode =
        (__typeof__(spu.voice[19].noise_mode))state_spu_get(in + at);
    at += 4;
    spu.voice[19].env_vol =
        (__typeof__(spu.voice[19].env_vol))state_spu_get(in + at);
    at += 4;
    spu.voice[19].env_counter =
        (__typeof__(spu.voice[19].env_counter))state_spu_get(in + at);
    at += 4;
    spu.voice[19].env_state =
        (__typeof__(spu.voice[19].env_state))state_spu_get(in + at);
    at += 4;
    spu.voice[19].key_off =
        (__typeof__(spu.voice[19].key_off))state_spu_get(in + at);
    at += 4;
    spu.voice[19].delay_ticks =
        (__typeof__(spu.voice[19].delay_ticks))state_spu_get(in + at);
    at += 4;
    spu.voice[19].adsr_lo =
        (__typeof__(spu.voice[19].adsr_lo))state_spu_get(in + at);
    at += 4;
    spu.voice[19].adsr_hi =
        (__typeof__(spu.voice[19].adsr_hi))state_spu_get(in + at);
    at += 4;
    spu.voice[19].samples[0] =
        (__typeof__(spu.voice[19].samples[0]))state_spu_get(in + at);
    at += 4;
    spu.voice[19].samples[1] =
        (__typeof__(spu.voice[19].samples[1]))state_spu_get(in + at);
    at += 4;
    spu.voice[19].samples[2] =
        (__typeof__(spu.voice[19].samples[2]))state_spu_get(in + at);
    at += 4;
    spu.voice[19].samples[3] =
        (__typeof__(spu.voice[19].samples[3]))state_spu_get(in + at);
    at += 4;
    spu.voice[19].samples[4] =
        (__typeof__(spu.voice[19].samples[4]))state_spu_get(in + at);
    at += 4;
    spu.voice[19].samples[5] =
        (__typeof__(spu.voice[19].samples[5]))state_spu_get(in + at);
    at += 4;
    spu.voice[19].samples[6] =
        (__typeof__(spu.voice[19].samples[6]))state_spu_get(in + at);
    at += 4;
    spu.voice[19].samples[7] =
        (__typeof__(spu.voice[19].samples[7]))state_spu_get(in + at);
    at += 4;
    spu.voice[19].samples[8] =
        (__typeof__(spu.voice[19].samples[8]))state_spu_get(in + at);
    at += 4;
    spu.voice[19].samples[9] =
        (__typeof__(spu.voice[19].samples[9]))state_spu_get(in + at);
    at += 4;
    spu.voice[19].samples[10] =
        (__typeof__(spu.voice[19].samples[10]))state_spu_get(in + at);
    at += 4;
    spu.voice[19].samples[11] =
        (__typeof__(spu.voice[19].samples[11]))state_spu_get(in + at);
    at += 4;
    spu.voice[19].samples[12] =
        (__typeof__(spu.voice[19].samples[12]))state_spu_get(in + at);
    at += 4;
    spu.voice[19].samples[13] =
        (__typeof__(spu.voice[19].samples[13]))state_spu_get(in + at);
    at += 4;
    spu.voice[19].samples[14] =
        (__typeof__(spu.voice[19].samples[14]))state_spu_get(in + at);
    at += 4;
    spu.voice[19].samples[15] =
        (__typeof__(spu.voice[19].samples[15]))state_spu_get(in + at);
    at += 4;
    spu.voice[19].samples[16] =
        (__typeof__(spu.voice[19].samples[16]))state_spu_get(in + at);
    at += 4;
    spu.voice[19].samples[17] =
        (__typeof__(spu.voice[19].samples[17]))state_spu_get(in + at);
    at += 4;
    spu.voice[19].samples[18] =
        (__typeof__(spu.voice[19].samples[18]))state_spu_get(in + at);
    at += 4;
    spu.voice[19].samples[19] =
        (__typeof__(spu.voice[19].samples[19]))state_spu_get(in + at);
    at += 4;
    spu.voice[19].samples[20] =
        (__typeof__(spu.voice[19].samples[20]))state_spu_get(in + at);
    at += 4;
    spu.voice[19].samples[21] =
        (__typeof__(spu.voice[19].samples[21]))state_spu_get(in + at);
    at += 4;
    spu.voice[19].samples[22] =
        (__typeof__(spu.voice[19].samples[22]))state_spu_get(in + at);
    at += 4;
    spu.voice[19].samples[23] =
        (__typeof__(spu.voice[19].samples[23]))state_spu_get(in + at);
    at += 4;
    spu.voice[19].samples[24] =
        (__typeof__(spu.voice[19].samples[24]))state_spu_get(in + at);
    at += 4;
    spu.voice[19].samples[25] =
        (__typeof__(spu.voice[19].samples[25]))state_spu_get(in + at);
    at += 4;
    spu.voice[19].samples[26] =
        (__typeof__(spu.voice[19].samples[26]))state_spu_get(in + at);
    at += 4;
    spu.voice[19].samples[27] =
        (__typeof__(spu.voice[19].samples[27]))state_spu_get(in + at);
    at += 4;
    spu.voice[19].gwin[0] =
        (__typeof__(spu.voice[19].gwin[0]))state_spu_get(in + at);
    at += 4;
    spu.voice[19].gwin[1] =
        (__typeof__(spu.voice[19].gwin[1]))state_spu_get(in + at);
    at += 4;
    spu.voice[19].gwin[2] =
        (__typeof__(spu.voice[19].gwin[2]))state_spu_get(in + at);
    at += 4;
    spu.voice[19].gwin[3] =
        (__typeof__(spu.voice[19].gwin[3]))state_spu_get(in + at);
    at += 4;
    spu.voice[19].volume_current[0] =
        (__typeof__(spu.voice[19].volume_current[0]))state_spu_get(in + at);
    at += 4;
    spu.voice[19].volume_current[1] =
        (__typeof__(spu.voice[19].volume_current[1]))state_spu_get(in + at);
    at += 4;
    spu.voice[20].cur_addr =
        (__typeof__(spu.voice[20].cur_addr))state_spu_get(in + at);
    at += 4;
    spu.voice[20].repeat_addr =
        (__typeof__(spu.voice[20].repeat_addr))state_spu_get(in + at);
    at += 4;
    spu.voice[20].hist1 =
        (__typeof__(spu.voice[20].hist1))state_spu_get(in + at);
    at += 4;
    spu.voice[20].hist2 =
        (__typeof__(spu.voice[20].hist2))state_spu_get(in + at);
    at += 4;
    spu.voice[20].block_flags =
        (__typeof__(spu.voice[20].block_flags))state_spu_get(in + at);
    at += 4;
    spu.voice[20].sample_idx =
        (__typeof__(spu.voice[20].sample_idx))state_spu_get(in + at);
    at += 4;
    spu.voice[20].spos = (__typeof__(spu.voice[20].spos))state_spu_get(in + at);
    at += 4;
    spu.voice[20].sinc = (__typeof__(spu.voice[20].sinc))state_spu_get(in + at);
    at += 4;
    spu.voice[20].gpos = (__typeof__(spu.voice[20].gpos))state_spu_get(in + at);
    at += 4;
    spu.voice[20].active =
        (__typeof__(spu.voice[20].active))state_spu_get(in + at);
    at += 4;
    spu.voice[20].key_on_pending =
        (__typeof__(spu.voice[20].key_on_pending))state_spu_get(in + at);
    at += 4;
    spu.voice[20].needs_decode =
        (__typeof__(spu.voice[20].needs_decode))state_spu_get(in + at);
    at += 4;
    spu.voice[20].noise_mode =
        (__typeof__(spu.voice[20].noise_mode))state_spu_get(in + at);
    at += 4;
    spu.voice[20].env_vol =
        (__typeof__(spu.voice[20].env_vol))state_spu_get(in + at);
    at += 4;
    spu.voice[20].env_counter =
        (__typeof__(spu.voice[20].env_counter))state_spu_get(in + at);
    at += 4;
    spu.voice[20].env_state =
        (__typeof__(spu.voice[20].env_state))state_spu_get(in + at);
    at += 4;
    spu.voice[20].key_off =
        (__typeof__(spu.voice[20].key_off))state_spu_get(in + at);
    at += 4;
    spu.voice[20].delay_ticks =
        (__typeof__(spu.voice[20].delay_ticks))state_spu_get(in + at);
    at += 4;
    spu.voice[20].adsr_lo =
        (__typeof__(spu.voice[20].adsr_lo))state_spu_get(in + at);
    at += 4;
    spu.voice[20].adsr_hi =
        (__typeof__(spu.voice[20].adsr_hi))state_spu_get(in + at);
    at += 4;
    spu.voice[20].samples[0] =
        (__typeof__(spu.voice[20].samples[0]))state_spu_get(in + at);
    at += 4;
    spu.voice[20].samples[1] =
        (__typeof__(spu.voice[20].samples[1]))state_spu_get(in + at);
    at += 4;
    spu.voice[20].samples[2] =
        (__typeof__(spu.voice[20].samples[2]))state_spu_get(in + at);
    at += 4;
    spu.voice[20].samples[3] =
        (__typeof__(spu.voice[20].samples[3]))state_spu_get(in + at);
    at += 4;
    spu.voice[20].samples[4] =
        (__typeof__(spu.voice[20].samples[4]))state_spu_get(in + at);
    at += 4;
    spu.voice[20].samples[5] =
        (__typeof__(spu.voice[20].samples[5]))state_spu_get(in + at);
    at += 4;
    spu.voice[20].samples[6] =
        (__typeof__(spu.voice[20].samples[6]))state_spu_get(in + at);
    at += 4;
    spu.voice[20].samples[7] =
        (__typeof__(spu.voice[20].samples[7]))state_spu_get(in + at);
    at += 4;
    spu.voice[20].samples[8] =
        (__typeof__(spu.voice[20].samples[8]))state_spu_get(in + at);
    at += 4;
    spu.voice[20].samples[9] =
        (__typeof__(spu.voice[20].samples[9]))state_spu_get(in + at);
    at += 4;
    spu.voice[20].samples[10] =
        (__typeof__(spu.voice[20].samples[10]))state_spu_get(in + at);
    at += 4;
    spu.voice[20].samples[11] =
        (__typeof__(spu.voice[20].samples[11]))state_spu_get(in + at);
    at += 4;
    spu.voice[20].samples[12] =
        (__typeof__(spu.voice[20].samples[12]))state_spu_get(in + at);
    at += 4;
    spu.voice[20].samples[13] =
        (__typeof__(spu.voice[20].samples[13]))state_spu_get(in + at);
    at += 4;
    spu.voice[20].samples[14] =
        (__typeof__(spu.voice[20].samples[14]))state_spu_get(in + at);
    at += 4;
    spu.voice[20].samples[15] =
        (__typeof__(spu.voice[20].samples[15]))state_spu_get(in + at);
    at += 4;
    spu.voice[20].samples[16] =
        (__typeof__(spu.voice[20].samples[16]))state_spu_get(in + at);
    at += 4;
    spu.voice[20].samples[17] =
        (__typeof__(spu.voice[20].samples[17]))state_spu_get(in + at);
    at += 4;
    spu.voice[20].samples[18] =
        (__typeof__(spu.voice[20].samples[18]))state_spu_get(in + at);
    at += 4;
    spu.voice[20].samples[19] =
        (__typeof__(spu.voice[20].samples[19]))state_spu_get(in + at);
    at += 4;
    spu.voice[20].samples[20] =
        (__typeof__(spu.voice[20].samples[20]))state_spu_get(in + at);
    at += 4;
    spu.voice[20].samples[21] =
        (__typeof__(spu.voice[20].samples[21]))state_spu_get(in + at);
    at += 4;
    spu.voice[20].samples[22] =
        (__typeof__(spu.voice[20].samples[22]))state_spu_get(in + at);
    at += 4;
    spu.voice[20].samples[23] =
        (__typeof__(spu.voice[20].samples[23]))state_spu_get(in + at);
    at += 4;
    spu.voice[20].samples[24] =
        (__typeof__(spu.voice[20].samples[24]))state_spu_get(in + at);
    at += 4;
    spu.voice[20].samples[25] =
        (__typeof__(spu.voice[20].samples[25]))state_spu_get(in + at);
    at += 4;
    spu.voice[20].samples[26] =
        (__typeof__(spu.voice[20].samples[26]))state_spu_get(in + at);
    at += 4;
    spu.voice[20].samples[27] =
        (__typeof__(spu.voice[20].samples[27]))state_spu_get(in + at);
    at += 4;
    spu.voice[20].gwin[0] =
        (__typeof__(spu.voice[20].gwin[0]))state_spu_get(in + at);
    at += 4;
    spu.voice[20].gwin[1] =
        (__typeof__(spu.voice[20].gwin[1]))state_spu_get(in + at);
    at += 4;
    spu.voice[20].gwin[2] =
        (__typeof__(spu.voice[20].gwin[2]))state_spu_get(in + at);
    at += 4;
    spu.voice[20].gwin[3] =
        (__typeof__(spu.voice[20].gwin[3]))state_spu_get(in + at);
    at += 4;
    spu.voice[20].volume_current[0] =
        (__typeof__(spu.voice[20].volume_current[0]))state_spu_get(in + at);
    at += 4;
    spu.voice[20].volume_current[1] =
        (__typeof__(spu.voice[20].volume_current[1]))state_spu_get(in + at);
    at += 4;
    spu.voice[21].cur_addr =
        (__typeof__(spu.voice[21].cur_addr))state_spu_get(in + at);
    at += 4;
    spu.voice[21].repeat_addr =
        (__typeof__(spu.voice[21].repeat_addr))state_spu_get(in + at);
    at += 4;
    spu.voice[21].hist1 =
        (__typeof__(spu.voice[21].hist1))state_spu_get(in + at);
    at += 4;
    spu.voice[21].hist2 =
        (__typeof__(spu.voice[21].hist2))state_spu_get(in + at);
    at += 4;
    spu.voice[21].block_flags =
        (__typeof__(spu.voice[21].block_flags))state_spu_get(in + at);
    at += 4;
    spu.voice[21].sample_idx =
        (__typeof__(spu.voice[21].sample_idx))state_spu_get(in + at);
    at += 4;
    spu.voice[21].spos = (__typeof__(spu.voice[21].spos))state_spu_get(in + at);
    at += 4;
    spu.voice[21].sinc = (__typeof__(spu.voice[21].sinc))state_spu_get(in + at);
    at += 4;
    spu.voice[21].gpos = (__typeof__(spu.voice[21].gpos))state_spu_get(in + at);
    at += 4;
    spu.voice[21].active =
        (__typeof__(spu.voice[21].active))state_spu_get(in + at);
    at += 4;
    spu.voice[21].key_on_pending =
        (__typeof__(spu.voice[21].key_on_pending))state_spu_get(in + at);
    at += 4;
    spu.voice[21].needs_decode =
        (__typeof__(spu.voice[21].needs_decode))state_spu_get(in + at);
    at += 4;
    spu.voice[21].noise_mode =
        (__typeof__(spu.voice[21].noise_mode))state_spu_get(in + at);
    at += 4;
    spu.voice[21].env_vol =
        (__typeof__(spu.voice[21].env_vol))state_spu_get(in + at);
    at += 4;
    spu.voice[21].env_counter =
        (__typeof__(spu.voice[21].env_counter))state_spu_get(in + at);
    at += 4;
    spu.voice[21].env_state =
        (__typeof__(spu.voice[21].env_state))state_spu_get(in + at);
    at += 4;
    spu.voice[21].key_off =
        (__typeof__(spu.voice[21].key_off))state_spu_get(in + at);
    at += 4;
    spu.voice[21].delay_ticks =
        (__typeof__(spu.voice[21].delay_ticks))state_spu_get(in + at);
    at += 4;
    spu.voice[21].adsr_lo =
        (__typeof__(spu.voice[21].adsr_lo))state_spu_get(in + at);
    at += 4;
    spu.voice[21].adsr_hi =
        (__typeof__(spu.voice[21].adsr_hi))state_spu_get(in + at);
    at += 4;
    spu.voice[21].samples[0] =
        (__typeof__(spu.voice[21].samples[0]))state_spu_get(in + at);
    at += 4;
    spu.voice[21].samples[1] =
        (__typeof__(spu.voice[21].samples[1]))state_spu_get(in + at);
    at += 4;
    spu.voice[21].samples[2] =
        (__typeof__(spu.voice[21].samples[2]))state_spu_get(in + at);
    at += 4;
    spu.voice[21].samples[3] =
        (__typeof__(spu.voice[21].samples[3]))state_spu_get(in + at);
    at += 4;
    spu.voice[21].samples[4] =
        (__typeof__(spu.voice[21].samples[4]))state_spu_get(in + at);
    at += 4;
    spu.voice[21].samples[5] =
        (__typeof__(spu.voice[21].samples[5]))state_spu_get(in + at);
    at += 4;
    spu.voice[21].samples[6] =
        (__typeof__(spu.voice[21].samples[6]))state_spu_get(in + at);
    at += 4;
    spu.voice[21].samples[7] =
        (__typeof__(spu.voice[21].samples[7]))state_spu_get(in + at);
    at += 4;
    spu.voice[21].samples[8] =
        (__typeof__(spu.voice[21].samples[8]))state_spu_get(in + at);
    at += 4;
    spu.voice[21].samples[9] =
        (__typeof__(spu.voice[21].samples[9]))state_spu_get(in + at);
    at += 4;
    spu.voice[21].samples[10] =
        (__typeof__(spu.voice[21].samples[10]))state_spu_get(in + at);
    at += 4;
    spu.voice[21].samples[11] =
        (__typeof__(spu.voice[21].samples[11]))state_spu_get(in + at);
    at += 4;
    spu.voice[21].samples[12] =
        (__typeof__(spu.voice[21].samples[12]))state_spu_get(in + at);
    at += 4;
    spu.voice[21].samples[13] =
        (__typeof__(spu.voice[21].samples[13]))state_spu_get(in + at);
    at += 4;
    spu.voice[21].samples[14] =
        (__typeof__(spu.voice[21].samples[14]))state_spu_get(in + at);
    at += 4;
    spu.voice[21].samples[15] =
        (__typeof__(spu.voice[21].samples[15]))state_spu_get(in + at);
    at += 4;
    spu.voice[21].samples[16] =
        (__typeof__(spu.voice[21].samples[16]))state_spu_get(in + at);
    at += 4;
    spu.voice[21].samples[17] =
        (__typeof__(spu.voice[21].samples[17]))state_spu_get(in + at);
    at += 4;
    spu.voice[21].samples[18] =
        (__typeof__(spu.voice[21].samples[18]))state_spu_get(in + at);
    at += 4;
    spu.voice[21].samples[19] =
        (__typeof__(spu.voice[21].samples[19]))state_spu_get(in + at);
    at += 4;
    spu.voice[21].samples[20] =
        (__typeof__(spu.voice[21].samples[20]))state_spu_get(in + at);
    at += 4;
    spu.voice[21].samples[21] =
        (__typeof__(spu.voice[21].samples[21]))state_spu_get(in + at);
    at += 4;
    spu.voice[21].samples[22] =
        (__typeof__(spu.voice[21].samples[22]))state_spu_get(in + at);
    at += 4;
    spu.voice[21].samples[23] =
        (__typeof__(spu.voice[21].samples[23]))state_spu_get(in + at);
    at += 4;
    spu.voice[21].samples[24] =
        (__typeof__(spu.voice[21].samples[24]))state_spu_get(in + at);
    at += 4;
    spu.voice[21].samples[25] =
        (__typeof__(spu.voice[21].samples[25]))state_spu_get(in + at);
    at += 4;
    spu.voice[21].samples[26] =
        (__typeof__(spu.voice[21].samples[26]))state_spu_get(in + at);
    at += 4;
    spu.voice[21].samples[27] =
        (__typeof__(spu.voice[21].samples[27]))state_spu_get(in + at);
    at += 4;
    spu.voice[21].gwin[0] =
        (__typeof__(spu.voice[21].gwin[0]))state_spu_get(in + at);
    at += 4;
    spu.voice[21].gwin[1] =
        (__typeof__(spu.voice[21].gwin[1]))state_spu_get(in + at);
    at += 4;
    spu.voice[21].gwin[2] =
        (__typeof__(spu.voice[21].gwin[2]))state_spu_get(in + at);
    at += 4;
    spu.voice[21].gwin[3] =
        (__typeof__(spu.voice[21].gwin[3]))state_spu_get(in + at);
    at += 4;
    spu.voice[21].volume_current[0] =
        (__typeof__(spu.voice[21].volume_current[0]))state_spu_get(in + at);
    at += 4;
    spu.voice[21].volume_current[1] =
        (__typeof__(spu.voice[21].volume_current[1]))state_spu_get(in + at);
    at += 4;
    spu.voice[22].cur_addr =
        (__typeof__(spu.voice[22].cur_addr))state_spu_get(in + at);
    at += 4;
    spu.voice[22].repeat_addr =
        (__typeof__(spu.voice[22].repeat_addr))state_spu_get(in + at);
    at += 4;
    spu.voice[22].hist1 =
        (__typeof__(spu.voice[22].hist1))state_spu_get(in + at);
    at += 4;
    spu.voice[22].hist2 =
        (__typeof__(spu.voice[22].hist2))state_spu_get(in + at);
    at += 4;
    spu.voice[22].block_flags =
        (__typeof__(spu.voice[22].block_flags))state_spu_get(in + at);
    at += 4;
    spu.voice[22].sample_idx =
        (__typeof__(spu.voice[22].sample_idx))state_spu_get(in + at);
    at += 4;
    spu.voice[22].spos = (__typeof__(spu.voice[22].spos))state_spu_get(in + at);
    at += 4;
    spu.voice[22].sinc = (__typeof__(spu.voice[22].sinc))state_spu_get(in + at);
    at += 4;
    spu.voice[22].gpos = (__typeof__(spu.voice[22].gpos))state_spu_get(in + at);
    at += 4;
    spu.voice[22].active =
        (__typeof__(spu.voice[22].active))state_spu_get(in + at);
    at += 4;
    spu.voice[22].key_on_pending =
        (__typeof__(spu.voice[22].key_on_pending))state_spu_get(in + at);
    at += 4;
    spu.voice[22].needs_decode =
        (__typeof__(spu.voice[22].needs_decode))state_spu_get(in + at);
    at += 4;
    spu.voice[22].noise_mode =
        (__typeof__(spu.voice[22].noise_mode))state_spu_get(in + at);
    at += 4;
    spu.voice[22].env_vol =
        (__typeof__(spu.voice[22].env_vol))state_spu_get(in + at);
    at += 4;
    spu.voice[22].env_counter =
        (__typeof__(spu.voice[22].env_counter))state_spu_get(in + at);
    at += 4;
    spu.voice[22].env_state =
        (__typeof__(spu.voice[22].env_state))state_spu_get(in + at);
    at += 4;
    spu.voice[22].key_off =
        (__typeof__(spu.voice[22].key_off))state_spu_get(in + at);
    at += 4;
    spu.voice[22].delay_ticks =
        (__typeof__(spu.voice[22].delay_ticks))state_spu_get(in + at);
    at += 4;
    spu.voice[22].adsr_lo =
        (__typeof__(spu.voice[22].adsr_lo))state_spu_get(in + at);
    at += 4;
    spu.voice[22].adsr_hi =
        (__typeof__(spu.voice[22].adsr_hi))state_spu_get(in + at);
    at += 4;
    spu.voice[22].samples[0] =
        (__typeof__(spu.voice[22].samples[0]))state_spu_get(in + at);
    at += 4;
    spu.voice[22].samples[1] =
        (__typeof__(spu.voice[22].samples[1]))state_spu_get(in + at);
    at += 4;
    spu.voice[22].samples[2] =
        (__typeof__(spu.voice[22].samples[2]))state_spu_get(in + at);
    at += 4;
    spu.voice[22].samples[3] =
        (__typeof__(spu.voice[22].samples[3]))state_spu_get(in + at);
    at += 4;
    spu.voice[22].samples[4] =
        (__typeof__(spu.voice[22].samples[4]))state_spu_get(in + at);
    at += 4;
    spu.voice[22].samples[5] =
        (__typeof__(spu.voice[22].samples[5]))state_spu_get(in + at);
    at += 4;
    spu.voice[22].samples[6] =
        (__typeof__(spu.voice[22].samples[6]))state_spu_get(in + at);
    at += 4;
    spu.voice[22].samples[7] =
        (__typeof__(spu.voice[22].samples[7]))state_spu_get(in + at);
    at += 4;
    spu.voice[22].samples[8] =
        (__typeof__(spu.voice[22].samples[8]))state_spu_get(in + at);
    at += 4;
    spu.voice[22].samples[9] =
        (__typeof__(spu.voice[22].samples[9]))state_spu_get(in + at);
    at += 4;
    spu.voice[22].samples[10] =
        (__typeof__(spu.voice[22].samples[10]))state_spu_get(in + at);
    at += 4;
    spu.voice[22].samples[11] =
        (__typeof__(spu.voice[22].samples[11]))state_spu_get(in + at);
    at += 4;
    spu.voice[22].samples[12] =
        (__typeof__(spu.voice[22].samples[12]))state_spu_get(in + at);
    at += 4;
    spu.voice[22].samples[13] =
        (__typeof__(spu.voice[22].samples[13]))state_spu_get(in + at);
    at += 4;
    spu.voice[22].samples[14] =
        (__typeof__(spu.voice[22].samples[14]))state_spu_get(in + at);
    at += 4;
    spu.voice[22].samples[15] =
        (__typeof__(spu.voice[22].samples[15]))state_spu_get(in + at);
    at += 4;
    spu.voice[22].samples[16] =
        (__typeof__(spu.voice[22].samples[16]))state_spu_get(in + at);
    at += 4;
    spu.voice[22].samples[17] =
        (__typeof__(spu.voice[22].samples[17]))state_spu_get(in + at);
    at += 4;
    spu.voice[22].samples[18] =
        (__typeof__(spu.voice[22].samples[18]))state_spu_get(in + at);
    at += 4;
    spu.voice[22].samples[19] =
        (__typeof__(spu.voice[22].samples[19]))state_spu_get(in + at);
    at += 4;
    spu.voice[22].samples[20] =
        (__typeof__(spu.voice[22].samples[20]))state_spu_get(in + at);
    at += 4;
    spu.voice[22].samples[21] =
        (__typeof__(spu.voice[22].samples[21]))state_spu_get(in + at);
    at += 4;
    spu.voice[22].samples[22] =
        (__typeof__(spu.voice[22].samples[22]))state_spu_get(in + at);
    at += 4;
    spu.voice[22].samples[23] =
        (__typeof__(spu.voice[22].samples[23]))state_spu_get(in + at);
    at += 4;
    spu.voice[22].samples[24] =
        (__typeof__(spu.voice[22].samples[24]))state_spu_get(in + at);
    at += 4;
    spu.voice[22].samples[25] =
        (__typeof__(spu.voice[22].samples[25]))state_spu_get(in + at);
    at += 4;
    spu.voice[22].samples[26] =
        (__typeof__(spu.voice[22].samples[26]))state_spu_get(in + at);
    at += 4;
    spu.voice[22].samples[27] =
        (__typeof__(spu.voice[22].samples[27]))state_spu_get(in + at);
    at += 4;
    spu.voice[22].gwin[0] =
        (__typeof__(spu.voice[22].gwin[0]))state_spu_get(in + at);
    at += 4;
    spu.voice[22].gwin[1] =
        (__typeof__(spu.voice[22].gwin[1]))state_spu_get(in + at);
    at += 4;
    spu.voice[22].gwin[2] =
        (__typeof__(spu.voice[22].gwin[2]))state_spu_get(in + at);
    at += 4;
    spu.voice[22].gwin[3] =
        (__typeof__(spu.voice[22].gwin[3]))state_spu_get(in + at);
    at += 4;
    spu.voice[22].volume_current[0] =
        (__typeof__(spu.voice[22].volume_current[0]))state_spu_get(in + at);
    at += 4;
    spu.voice[22].volume_current[1] =
        (__typeof__(spu.voice[22].volume_current[1]))state_spu_get(in + at);
    at += 4;
    spu.voice[23].cur_addr =
        (__typeof__(spu.voice[23].cur_addr))state_spu_get(in + at);
    at += 4;
    spu.voice[23].repeat_addr =
        (__typeof__(spu.voice[23].repeat_addr))state_spu_get(in + at);
    at += 4;
    spu.voice[23].hist1 =
        (__typeof__(spu.voice[23].hist1))state_spu_get(in + at);
    at += 4;
    spu.voice[23].hist2 =
        (__typeof__(spu.voice[23].hist2))state_spu_get(in + at);
    at += 4;
    spu.voice[23].block_flags =
        (__typeof__(spu.voice[23].block_flags))state_spu_get(in + at);
    at += 4;
    spu.voice[23].sample_idx =
        (__typeof__(spu.voice[23].sample_idx))state_spu_get(in + at);
    at += 4;
    spu.voice[23].spos = (__typeof__(spu.voice[23].spos))state_spu_get(in + at);
    at += 4;
    spu.voice[23].sinc = (__typeof__(spu.voice[23].sinc))state_spu_get(in + at);
    at += 4;
    spu.voice[23].gpos = (__typeof__(spu.voice[23].gpos))state_spu_get(in + at);
    at += 4;
    spu.voice[23].active =
        (__typeof__(spu.voice[23].active))state_spu_get(in + at);
    at += 4;
    spu.voice[23].key_on_pending =
        (__typeof__(spu.voice[23].key_on_pending))state_spu_get(in + at);
    at += 4;
    spu.voice[23].needs_decode =
        (__typeof__(spu.voice[23].needs_decode))state_spu_get(in + at);
    at += 4;
    spu.voice[23].noise_mode =
        (__typeof__(spu.voice[23].noise_mode))state_spu_get(in + at);
    at += 4;
    spu.voice[23].env_vol =
        (__typeof__(spu.voice[23].env_vol))state_spu_get(in + at);
    at += 4;
    spu.voice[23].env_counter =
        (__typeof__(spu.voice[23].env_counter))state_spu_get(in + at);
    at += 4;
    spu.voice[23].env_state =
        (__typeof__(spu.voice[23].env_state))state_spu_get(in + at);
    at += 4;
    spu.voice[23].key_off =
        (__typeof__(spu.voice[23].key_off))state_spu_get(in + at);
    at += 4;
    spu.voice[23].delay_ticks =
        (__typeof__(spu.voice[23].delay_ticks))state_spu_get(in + at);
    at += 4;
    spu.voice[23].adsr_lo =
        (__typeof__(spu.voice[23].adsr_lo))state_spu_get(in + at);
    at += 4;
    spu.voice[23].adsr_hi =
        (__typeof__(spu.voice[23].adsr_hi))state_spu_get(in + at);
    at += 4;
    spu.voice[23].samples[0] =
        (__typeof__(spu.voice[23].samples[0]))state_spu_get(in + at);
    at += 4;
    spu.voice[23].samples[1] =
        (__typeof__(spu.voice[23].samples[1]))state_spu_get(in + at);
    at += 4;
    spu.voice[23].samples[2] =
        (__typeof__(spu.voice[23].samples[2]))state_spu_get(in + at);
    at += 4;
    spu.voice[23].samples[3] =
        (__typeof__(spu.voice[23].samples[3]))state_spu_get(in + at);
    at += 4;
    spu.voice[23].samples[4] =
        (__typeof__(spu.voice[23].samples[4]))state_spu_get(in + at);
    at += 4;
    spu.voice[23].samples[5] =
        (__typeof__(spu.voice[23].samples[5]))state_spu_get(in + at);
    at += 4;
    spu.voice[23].samples[6] =
        (__typeof__(spu.voice[23].samples[6]))state_spu_get(in + at);
    at += 4;
    spu.voice[23].samples[7] =
        (__typeof__(spu.voice[23].samples[7]))state_spu_get(in + at);
    at += 4;
    spu.voice[23].samples[8] =
        (__typeof__(spu.voice[23].samples[8]))state_spu_get(in + at);
    at += 4;
    spu.voice[23].samples[9] =
        (__typeof__(spu.voice[23].samples[9]))state_spu_get(in + at);
    at += 4;
    spu.voice[23].samples[10] =
        (__typeof__(spu.voice[23].samples[10]))state_spu_get(in + at);
    at += 4;
    spu.voice[23].samples[11] =
        (__typeof__(spu.voice[23].samples[11]))state_spu_get(in + at);
    at += 4;
    spu.voice[23].samples[12] =
        (__typeof__(spu.voice[23].samples[12]))state_spu_get(in + at);
    at += 4;
    spu.voice[23].samples[13] =
        (__typeof__(spu.voice[23].samples[13]))state_spu_get(in + at);
    at += 4;
    spu.voice[23].samples[14] =
        (__typeof__(spu.voice[23].samples[14]))state_spu_get(in + at);
    at += 4;
    spu.voice[23].samples[15] =
        (__typeof__(spu.voice[23].samples[15]))state_spu_get(in + at);
    at += 4;
    spu.voice[23].samples[16] =
        (__typeof__(spu.voice[23].samples[16]))state_spu_get(in + at);
    at += 4;
    spu.voice[23].samples[17] =
        (__typeof__(spu.voice[23].samples[17]))state_spu_get(in + at);
    at += 4;
    spu.voice[23].samples[18] =
        (__typeof__(spu.voice[23].samples[18]))state_spu_get(in + at);
    at += 4;
    spu.voice[23].samples[19] =
        (__typeof__(spu.voice[23].samples[19]))state_spu_get(in + at);
    at += 4;
    spu.voice[23].samples[20] =
        (__typeof__(spu.voice[23].samples[20]))state_spu_get(in + at);
    at += 4;
    spu.voice[23].samples[21] =
        (__typeof__(spu.voice[23].samples[21]))state_spu_get(in + at);
    at += 4;
    spu.voice[23].samples[22] =
        (__typeof__(spu.voice[23].samples[22]))state_spu_get(in + at);
    at += 4;
    spu.voice[23].samples[23] =
        (__typeof__(spu.voice[23].samples[23]))state_spu_get(in + at);
    at += 4;
    spu.voice[23].samples[24] =
        (__typeof__(spu.voice[23].samples[24]))state_spu_get(in + at);
    at += 4;
    spu.voice[23].samples[25] =
        (__typeof__(spu.voice[23].samples[25]))state_spu_get(in + at);
    at += 4;
    spu.voice[23].samples[26] =
        (__typeof__(spu.voice[23].samples[26]))state_spu_get(in + at);
    at += 4;
    spu.voice[23].samples[27] =
        (__typeof__(spu.voice[23].samples[27]))state_spu_get(in + at);
    at += 4;
    spu.voice[23].gwin[0] =
        (__typeof__(spu.voice[23].gwin[0]))state_spu_get(in + at);
    at += 4;
    spu.voice[23].gwin[1] =
        (__typeof__(spu.voice[23].gwin[1]))state_spu_get(in + at);
    at += 4;
    spu.voice[23].gwin[2] =
        (__typeof__(spu.voice[23].gwin[2]))state_spu_get(in + at);
    at += 4;
    spu.voice[23].gwin[3] =
        (__typeof__(spu.voice[23].gwin[3]))state_spu_get(in + at);
    at += 4;
    spu.voice[23].volume_current[0] =
        (__typeof__(spu.voice[23].volume_current[0]))state_spu_get(in + at);
    at += 4;
    spu.voice[23].volume_current[1] =
        (__typeof__(spu.voice[23].volume_current[1]))state_spu_get(in + at);
    at += 4;
    spu.main_volume[0] = (__typeof__(spu.main_volume[0]))state_spu_get(in + at);
    at += 4;
    spu.main_volume[1] = (__typeof__(spu.main_volume[1]))state_spu_get(in + at);
    at += 4;
    for (unsigned i = 0; i < 8192; i++) {
        spu.cd_ring[i] = (short)state_spu_get(in + at);
        at += 4;
    }
    _spu_RXX->raw[0] = (__typeof__(_spu_RXX->raw[0]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[1] = (__typeof__(_spu_RXX->raw[1]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[2] = (__typeof__(_spu_RXX->raw[2]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[3] = (__typeof__(_spu_RXX->raw[3]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[4] = (__typeof__(_spu_RXX->raw[4]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[5] = (__typeof__(_spu_RXX->raw[5]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[6] = (__typeof__(_spu_RXX->raw[6]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[7] = (__typeof__(_spu_RXX->raw[7]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[8] = (__typeof__(_spu_RXX->raw[8]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[9] = (__typeof__(_spu_RXX->raw[9]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[10] = (__typeof__(_spu_RXX->raw[10]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[11] = (__typeof__(_spu_RXX->raw[11]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[12] = (__typeof__(_spu_RXX->raw[12]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[13] = (__typeof__(_spu_RXX->raw[13]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[14] = (__typeof__(_spu_RXX->raw[14]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[15] = (__typeof__(_spu_RXX->raw[15]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[16] = (__typeof__(_spu_RXX->raw[16]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[17] = (__typeof__(_spu_RXX->raw[17]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[18] = (__typeof__(_spu_RXX->raw[18]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[19] = (__typeof__(_spu_RXX->raw[19]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[20] = (__typeof__(_spu_RXX->raw[20]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[21] = (__typeof__(_spu_RXX->raw[21]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[22] = (__typeof__(_spu_RXX->raw[22]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[23] = (__typeof__(_spu_RXX->raw[23]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[24] = (__typeof__(_spu_RXX->raw[24]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[25] = (__typeof__(_spu_RXX->raw[25]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[26] = (__typeof__(_spu_RXX->raw[26]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[27] = (__typeof__(_spu_RXX->raw[27]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[28] = (__typeof__(_spu_RXX->raw[28]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[29] = (__typeof__(_spu_RXX->raw[29]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[30] = (__typeof__(_spu_RXX->raw[30]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[31] = (__typeof__(_spu_RXX->raw[31]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[32] = (__typeof__(_spu_RXX->raw[32]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[33] = (__typeof__(_spu_RXX->raw[33]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[34] = (__typeof__(_spu_RXX->raw[34]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[35] = (__typeof__(_spu_RXX->raw[35]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[36] = (__typeof__(_spu_RXX->raw[36]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[37] = (__typeof__(_spu_RXX->raw[37]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[38] = (__typeof__(_spu_RXX->raw[38]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[39] = (__typeof__(_spu_RXX->raw[39]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[40] = (__typeof__(_spu_RXX->raw[40]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[41] = (__typeof__(_spu_RXX->raw[41]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[42] = (__typeof__(_spu_RXX->raw[42]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[43] = (__typeof__(_spu_RXX->raw[43]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[44] = (__typeof__(_spu_RXX->raw[44]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[45] = (__typeof__(_spu_RXX->raw[45]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[46] = (__typeof__(_spu_RXX->raw[46]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[47] = (__typeof__(_spu_RXX->raw[47]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[48] = (__typeof__(_spu_RXX->raw[48]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[49] = (__typeof__(_spu_RXX->raw[49]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[50] = (__typeof__(_spu_RXX->raw[50]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[51] = (__typeof__(_spu_RXX->raw[51]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[52] = (__typeof__(_spu_RXX->raw[52]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[53] = (__typeof__(_spu_RXX->raw[53]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[54] = (__typeof__(_spu_RXX->raw[54]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[55] = (__typeof__(_spu_RXX->raw[55]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[56] = (__typeof__(_spu_RXX->raw[56]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[57] = (__typeof__(_spu_RXX->raw[57]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[58] = (__typeof__(_spu_RXX->raw[58]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[59] = (__typeof__(_spu_RXX->raw[59]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[60] = (__typeof__(_spu_RXX->raw[60]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[61] = (__typeof__(_spu_RXX->raw[61]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[62] = (__typeof__(_spu_RXX->raw[62]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[63] = (__typeof__(_spu_RXX->raw[63]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[64] = (__typeof__(_spu_RXX->raw[64]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[65] = (__typeof__(_spu_RXX->raw[65]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[66] = (__typeof__(_spu_RXX->raw[66]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[67] = (__typeof__(_spu_RXX->raw[67]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[68] = (__typeof__(_spu_RXX->raw[68]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[69] = (__typeof__(_spu_RXX->raw[69]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[70] = (__typeof__(_spu_RXX->raw[70]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[71] = (__typeof__(_spu_RXX->raw[71]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[72] = (__typeof__(_spu_RXX->raw[72]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[73] = (__typeof__(_spu_RXX->raw[73]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[74] = (__typeof__(_spu_RXX->raw[74]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[75] = (__typeof__(_spu_RXX->raw[75]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[76] = (__typeof__(_spu_RXX->raw[76]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[77] = (__typeof__(_spu_RXX->raw[77]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[78] = (__typeof__(_spu_RXX->raw[78]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[79] = (__typeof__(_spu_RXX->raw[79]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[80] = (__typeof__(_spu_RXX->raw[80]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[81] = (__typeof__(_spu_RXX->raw[81]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[82] = (__typeof__(_spu_RXX->raw[82]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[83] = (__typeof__(_spu_RXX->raw[83]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[84] = (__typeof__(_spu_RXX->raw[84]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[85] = (__typeof__(_spu_RXX->raw[85]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[86] = (__typeof__(_spu_RXX->raw[86]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[87] = (__typeof__(_spu_RXX->raw[87]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[88] = (__typeof__(_spu_RXX->raw[88]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[89] = (__typeof__(_spu_RXX->raw[89]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[90] = (__typeof__(_spu_RXX->raw[90]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[91] = (__typeof__(_spu_RXX->raw[91]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[92] = (__typeof__(_spu_RXX->raw[92]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[93] = (__typeof__(_spu_RXX->raw[93]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[94] = (__typeof__(_spu_RXX->raw[94]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[95] = (__typeof__(_spu_RXX->raw[95]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[96] = (__typeof__(_spu_RXX->raw[96]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[97] = (__typeof__(_spu_RXX->raw[97]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[98] = (__typeof__(_spu_RXX->raw[98]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[99] = (__typeof__(_spu_RXX->raw[99]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[100] = (__typeof__(_spu_RXX->raw[100]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[101] = (__typeof__(_spu_RXX->raw[101]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[102] = (__typeof__(_spu_RXX->raw[102]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[103] = (__typeof__(_spu_RXX->raw[103]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[104] = (__typeof__(_spu_RXX->raw[104]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[105] = (__typeof__(_spu_RXX->raw[105]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[106] = (__typeof__(_spu_RXX->raw[106]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[107] = (__typeof__(_spu_RXX->raw[107]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[108] = (__typeof__(_spu_RXX->raw[108]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[109] = (__typeof__(_spu_RXX->raw[109]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[110] = (__typeof__(_spu_RXX->raw[110]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[111] = (__typeof__(_spu_RXX->raw[111]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[112] = (__typeof__(_spu_RXX->raw[112]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[113] = (__typeof__(_spu_RXX->raw[113]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[114] = (__typeof__(_spu_RXX->raw[114]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[115] = (__typeof__(_spu_RXX->raw[115]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[116] = (__typeof__(_spu_RXX->raw[116]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[117] = (__typeof__(_spu_RXX->raw[117]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[118] = (__typeof__(_spu_RXX->raw[118]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[119] = (__typeof__(_spu_RXX->raw[119]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[120] = (__typeof__(_spu_RXX->raw[120]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[121] = (__typeof__(_spu_RXX->raw[121]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[122] = (__typeof__(_spu_RXX->raw[122]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[123] = (__typeof__(_spu_RXX->raw[123]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[124] = (__typeof__(_spu_RXX->raw[124]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[125] = (__typeof__(_spu_RXX->raw[125]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[126] = (__typeof__(_spu_RXX->raw[126]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[127] = (__typeof__(_spu_RXX->raw[127]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[128] = (__typeof__(_spu_RXX->raw[128]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[129] = (__typeof__(_spu_RXX->raw[129]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[130] = (__typeof__(_spu_RXX->raw[130]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[131] = (__typeof__(_spu_RXX->raw[131]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[132] = (__typeof__(_spu_RXX->raw[132]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[133] = (__typeof__(_spu_RXX->raw[133]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[134] = (__typeof__(_spu_RXX->raw[134]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[135] = (__typeof__(_spu_RXX->raw[135]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[136] = (__typeof__(_spu_RXX->raw[136]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[137] = (__typeof__(_spu_RXX->raw[137]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[138] = (__typeof__(_spu_RXX->raw[138]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[139] = (__typeof__(_spu_RXX->raw[139]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[140] = (__typeof__(_spu_RXX->raw[140]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[141] = (__typeof__(_spu_RXX->raw[141]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[142] = (__typeof__(_spu_RXX->raw[142]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[143] = (__typeof__(_spu_RXX->raw[143]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[144] = (__typeof__(_spu_RXX->raw[144]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[145] = (__typeof__(_spu_RXX->raw[145]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[146] = (__typeof__(_spu_RXX->raw[146]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[147] = (__typeof__(_spu_RXX->raw[147]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[148] = (__typeof__(_spu_RXX->raw[148]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[149] = (__typeof__(_spu_RXX->raw[149]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[150] = (__typeof__(_spu_RXX->raw[150]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[151] = (__typeof__(_spu_RXX->raw[151]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[152] = (__typeof__(_spu_RXX->raw[152]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[153] = (__typeof__(_spu_RXX->raw[153]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[154] = (__typeof__(_spu_RXX->raw[154]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[155] = (__typeof__(_spu_RXX->raw[155]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[156] = (__typeof__(_spu_RXX->raw[156]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[157] = (__typeof__(_spu_RXX->raw[157]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[158] = (__typeof__(_spu_RXX->raw[158]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[159] = (__typeof__(_spu_RXX->raw[159]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[160] = (__typeof__(_spu_RXX->raw[160]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[161] = (__typeof__(_spu_RXX->raw[161]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[162] = (__typeof__(_spu_RXX->raw[162]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[163] = (__typeof__(_spu_RXX->raw[163]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[164] = (__typeof__(_spu_RXX->raw[164]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[165] = (__typeof__(_spu_RXX->raw[165]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[166] = (__typeof__(_spu_RXX->raw[166]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[167] = (__typeof__(_spu_RXX->raw[167]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[168] = (__typeof__(_spu_RXX->raw[168]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[169] = (__typeof__(_spu_RXX->raw[169]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[170] = (__typeof__(_spu_RXX->raw[170]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[171] = (__typeof__(_spu_RXX->raw[171]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[172] = (__typeof__(_spu_RXX->raw[172]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[173] = (__typeof__(_spu_RXX->raw[173]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[174] = (__typeof__(_spu_RXX->raw[174]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[175] = (__typeof__(_spu_RXX->raw[175]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[176] = (__typeof__(_spu_RXX->raw[176]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[177] = (__typeof__(_spu_RXX->raw[177]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[178] = (__typeof__(_spu_RXX->raw[178]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[179] = (__typeof__(_spu_RXX->raw[179]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[180] = (__typeof__(_spu_RXX->raw[180]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[181] = (__typeof__(_spu_RXX->raw[181]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[182] = (__typeof__(_spu_RXX->raw[182]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[183] = (__typeof__(_spu_RXX->raw[183]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[184] = (__typeof__(_spu_RXX->raw[184]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[185] = (__typeof__(_spu_RXX->raw[185]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[186] = (__typeof__(_spu_RXX->raw[186]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[187] = (__typeof__(_spu_RXX->raw[187]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[188] = (__typeof__(_spu_RXX->raw[188]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[189] = (__typeof__(_spu_RXX->raw[189]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[190] = (__typeof__(_spu_RXX->raw[190]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[191] = (__typeof__(_spu_RXX->raw[191]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[192] = (__typeof__(_spu_RXX->raw[192]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[193] = (__typeof__(_spu_RXX->raw[193]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[194] = (__typeof__(_spu_RXX->raw[194]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[195] = (__typeof__(_spu_RXX->raw[195]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[196] = (__typeof__(_spu_RXX->raw[196]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[197] = (__typeof__(_spu_RXX->raw[197]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[198] = (__typeof__(_spu_RXX->raw[198]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[199] = (__typeof__(_spu_RXX->raw[199]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[200] = (__typeof__(_spu_RXX->raw[200]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[201] = (__typeof__(_spu_RXX->raw[201]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[202] = (__typeof__(_spu_RXX->raw[202]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[203] = (__typeof__(_spu_RXX->raw[203]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[204] = (__typeof__(_spu_RXX->raw[204]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[205] = (__typeof__(_spu_RXX->raw[205]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[206] = (__typeof__(_spu_RXX->raw[206]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[207] = (__typeof__(_spu_RXX->raw[207]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[208] = (__typeof__(_spu_RXX->raw[208]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[209] = (__typeof__(_spu_RXX->raw[209]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[210] = (__typeof__(_spu_RXX->raw[210]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[211] = (__typeof__(_spu_RXX->raw[211]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[212] = (__typeof__(_spu_RXX->raw[212]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[213] = (__typeof__(_spu_RXX->raw[213]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[214] = (__typeof__(_spu_RXX->raw[214]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[215] = (__typeof__(_spu_RXX->raw[215]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[216] = (__typeof__(_spu_RXX->raw[216]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[217] = (__typeof__(_spu_RXX->raw[217]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[218] = (__typeof__(_spu_RXX->raw[218]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[219] = (__typeof__(_spu_RXX->raw[219]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[220] = (__typeof__(_spu_RXX->raw[220]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[221] = (__typeof__(_spu_RXX->raw[221]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[222] = (__typeof__(_spu_RXX->raw[222]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[223] = (__typeof__(_spu_RXX->raw[223]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[224] = (__typeof__(_spu_RXX->raw[224]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[225] = (__typeof__(_spu_RXX->raw[225]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[226] = (__typeof__(_spu_RXX->raw[226]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[227] = (__typeof__(_spu_RXX->raw[227]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[228] = (__typeof__(_spu_RXX->raw[228]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[229] = (__typeof__(_spu_RXX->raw[229]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[230] = (__typeof__(_spu_RXX->raw[230]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[231] = (__typeof__(_spu_RXX->raw[231]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[232] = (__typeof__(_spu_RXX->raw[232]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[233] = (__typeof__(_spu_RXX->raw[233]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[234] = (__typeof__(_spu_RXX->raw[234]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[235] = (__typeof__(_spu_RXX->raw[235]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[236] = (__typeof__(_spu_RXX->raw[236]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[237] = (__typeof__(_spu_RXX->raw[237]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[238] = (__typeof__(_spu_RXX->raw[238]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[239] = (__typeof__(_spu_RXX->raw[239]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[240] = (__typeof__(_spu_RXX->raw[240]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[241] = (__typeof__(_spu_RXX->raw[241]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[242] = (__typeof__(_spu_RXX->raw[242]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[243] = (__typeof__(_spu_RXX->raw[243]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[244] = (__typeof__(_spu_RXX->raw[244]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[245] = (__typeof__(_spu_RXX->raw[245]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[246] = (__typeof__(_spu_RXX->raw[246]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[247] = (__typeof__(_spu_RXX->raw[247]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[248] = (__typeof__(_spu_RXX->raw[248]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[249] = (__typeof__(_spu_RXX->raw[249]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[250] = (__typeof__(_spu_RXX->raw[250]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[251] = (__typeof__(_spu_RXX->raw[251]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[252] = (__typeof__(_spu_RXX->raw[252]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[253] = (__typeof__(_spu_RXX->raw[253]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[254] = (__typeof__(_spu_RXX->raw[254]))state_spu_get(in + at);
    at += 4;
    _spu_RXX->raw[255] = (__typeof__(_spu_RXX->raw[255]))state_spu_get(in + at);
    at += 4;
    return at == bytes;
}
#endif
