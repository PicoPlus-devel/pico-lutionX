// dx_audio.c -- sound output: the mixer's ring (src/aulib), played by core1 to HDMI or the
// headphone jack. From pico-quake2's q2_audio.c.
//
// Core0 mixes (aulib_mix, in thread context because decoders read from the SD card) into
// a ring of 16-bit stereo frames at 22050 Hz, kept about MIX_AHEAD frames ahead of the
// play position by dx_audio_update, which the SDL backend calls whenever the engine
// polls for events, presents a frame or waits; dx_audio_idle mixes further ahead (up to
// IDLE_AHEAD) while a present waits for the vertical blank. Core1 plays it: pico_hdmi's
// core1 loop calls dx_audio_core1_task between scanline interrupts, which takes frames at
// the play position, interpolates them to 44100 Hz and hands them to the active sink:
//
//   HDMI   data-island audio in the video signal (HDMI display mode)
//   jack   I2S to the board's DAC: on the Fruit Jam the headphones while they are plugged
//          in, and in DVI display mode its speaker otherwise
//
// In HDMI mode the Fruit Jam's speaker never plays (as in pico-duke3D), and the jack gets
// silence while HDMI is active so the DAC's PLL stays locked and plugging in does not pop.
// A board whose I2S DAC has no headphone detect (the PCM5100A of HW_CONFIG 2) plays to both
// sinks at once in HDMI mode.
//
// DVI display mode carries no audio, and the HSTX driver does not take data islands from
// the queue then, so the HDMI sink is never used in it: everything goes to I2S
// (apply_route). A board without a working DAC is silent in DVI mode.
//
// A board without I2S but with a PWM audio jack (the Olimex RP2040-PICO-PC,
// PWM_AUDIO_PIN_L in its header) has the jack on pico_shared's pwm_audio instead: it plays
// with HDMI as a PCM5100A does, and alone in DVI mode, kept about half full (PWM_TARGET).
// pwm_audio absorbs the small difference between its clock (clk_sys) and HDMI's by
// dropping or repeating a sample. As in pico-quake2.
//
// The LCD of the Fruit Jam Touch Deck (DX_LCD) has no HDMI: the sound always goes to I2S
// there, as in DVI mode.
//
// Play stops at the last mixed frame instead of wrapping into stale audio: when core0
// stalls (level loading, flash writes) the sink gets silence.
//
// Core1 may run from flash here (the I2S driver's level query), so it stops pumping while
// flash is written (dx_audio_hold, from dx_flash.c), when XIP is off.

#include <stdio.h>
#include <string.h>

#include "pico/stdlib.h"
#include "hardware/dma.h"
#include "hardware/sync.h"

#include "audio_i2s.h"
#include "tlv320dac3100.h"
#include "pwm_audio.h"				// the PWM audio jack (no-op stubs without one)
#if !DX_LCD
#include "hstx_packet.h"
#include "hstx_data_island_queue.h"
#include "video_output.h"
#endif

#include "aulib_mix.h"

#include "dx_audio.h"
#include "dx_display.h"
#include "dx_prof.h"

#define MIX_RATE		22050
#define OUT_RATE		(MIX_RATE * 2)
#define RING_FRAMES		4096		// 186 ms
#define MIX_AHEAD		2048		// frames kept mixed ahead of the play position (93 ms)
#define IDLE_AHEAD		3072		// ... and while core0 waits for the vertical blank (139 ms)
#define IDLE_STEP		256			// frames per dx_audio_idle call
#define I2S_DMA_CHAN	6			// channels 4+ interrupt on DMA_IRQ_1; HSTX owns DMA_IRQ_0

// How much audio the sinks are kept filled with
#define DI_TARGET		192			// data islands (4 samples each, 17 ms) of the 256-island HDMI queue
#define I2S_TARGET		2048		// samples (46 ms) of the I2S ring (I2S_AUDIO_RING_SIZE 4096)
#define PWM_TARGET		1024		// frames (23 ms) of pwm_audio's 2048: half, where it starts

// The board's I2S DAC (board header); TLV320 is the Fruit Jam's codec with its jack
#ifndef DX_AUDIO_I2S_DRIVER
#define DX_AUDIO_I2S_DRIVER	PICO_AUDIO_I2S_DRIVER_TLV320
#endif
#define HAS_JACK_DETECT	(DX_AUDIO_I2S_DRIVER == PICO_AUDIO_I2S_DRIVER_TLV320)
#define HAS_I2S			(DX_AUDIO_I2S_DRIVER != PICO_AUDIO_I2S_DRIVER_NONE)
// The jack is the PWM output on a board without I2S that has one
#define JACK_IS_PWM		(!HAS_I2S && PWM_AUDIO_IS_ENABLED)

typedef enum { SINK_HDMI, SINK_JACK, SINK_BOTH } sink_t;

static uint32_t			ring[RING_FRAMES];		// L in bits 0-15, R in bits 16-31
static volatile uint32_t	play_pos;				// frames played since dx_audio_init
static volatile uint32_t	painted_end;			// play_pos value up to which the ring is mixed
static bool				audio_up;
static volatile sink_t	sink = SINK_HDMI;
static bool				i2s_ok;
static bool				jack_ok;		// i2s_ok, or a PWM jack
static bool				hp_in;			// headphones plugged in (TLV320 jack detect)
static volatile bool	route_dirty = true;	// sink to be decided again (core0)
static int16_t			prev_l, prev_r;

// core0 <-> core1 handshake around flash writes
static volatile bool	hold;
static volatile bool	pumping;

#if DX_LCD
// No HDMI on the LCD: the sink is always the jack (apply_route). These stand in for the
// HDMI queue, which is full as far as sink_room is concerned.
static inline void push_hdmi (int16_t l, int16_t r)
{
	(void)l;
	(void)r;
}

static inline uint32_t hstx_di_queue_get_level (void)
{
	return DI_TARGET;
}
#else
// HDMI: 4 samples per data island
static audio_sample_t	di_acc[4];
static int				di_count;
static int				di_frame;

static void __not_in_flash_func(push_hdmi) (int16_t l, int16_t r)
{
	hstx_packet_t		packet;
	hstx_data_island_t	island;

	di_acc[di_count].left = l;
	di_acc[di_count].right = r;
	if (++di_count < 4)
		return;
	di_count = 0;
	di_frame = hstx_packet_set_audio_samples_cs (&packet, di_acc, 4, di_frame);
	hstx_encode_data_island (&island, &packet, false, true);
	hstx_di_queue_push (&island);
}
#endif

static inline void __not_in_flash_func(push_jack) (int16_t l, int16_t r)
{
#if JACK_IS_PWM
	pwm_audio_push (l, r);
#else
	audio_i2s_enqueue_sample (((uint32_t)(uint16_t)l << 16) | (uint16_t)r);
#endif
}

static inline void __not_in_flash_func(push) (sink_t s, int16_t l, int16_t r)
{
	if (s != SINK_JACK)
		push_hdmi (l, r);
	if (s != SINK_HDMI)
		push_jack (l, r);
}

// Output samples (44.1 kHz) the active sink can take before reaching its target;
// for both sinks, what the fuller one can take.
static int __not_in_flash_func(sink_room) (sink_t s, int *i2s_free)
{
	int		jack = 0, hdmi = 0;

	*i2s_free = i2s_ok ? audio_i2s_get_freebuffer_size () : 0;
	if (s != SINK_HDMI)
	{
#if JACK_IS_PWM
		int	queued = (int)pwm_audio_get_fill ();
		jack = queued < PWM_TARGET ? PWM_TARGET - queued : 0;
#else
		int	queued = I2S_AUDIO_RING_SIZE - 1 - *i2s_free;
		jack = queued < I2S_TARGET ? I2S_TARGET - queued : 0;
#endif
	}
	if (s != SINK_JACK)
	{
		int	level = (int)hstx_di_queue_get_level ();
		hdmi = level < DI_TARGET ? (DI_TARGET - level) * 4 : 0;
	}
	if (s == SINK_JACK)
		return jack;
	if (s == SINK_HDMI)
		return hdmi;
	return jack < hdmi ? jack : hdmi;
}

static void __not_in_flash_func(pump) (void)
{
	sink_t		s = sink;
	int			i2s_free;
	int			room = sink_room (s, &i2s_free);
	uint32_t	pos = play_pos;
	uint32_t	end = painted_end;

	while (room >= 2)
	{
		int16_t		l, r, ml, mr;
		uint32_t	f;

		if ((int32_t)(end - pos) <= 0)
		{
			// Nothing painted: silence, and the play position waits. HDMI alone
			// fills its own gaps; with both sinks each gets the same silence, so
			// their levels stay together.
			if (s != SINK_HDMI)
				while (room-- > 0)
					push (s, 0, 0);
			prev_l = prev_r = 0;
			break;
		}
		f = ring[pos & (RING_FRAMES - 1)];
		l = (int16_t)(f & 0xffff);
		r = (int16_t)(f >> 16);
		ml = (int16_t)((prev_l + l) >> 1);
		mr = (int16_t)((prev_r + r) >> 1);
		prev_l = l;
		prev_r = r;
		push (s, ml, mr);
		push (s, l, r);
		pos++;
		room -= 2;
	}
	play_pos = pos;

	// keep the jack's clock running on silence while HDMI plays
	if (s == SINK_HDMI && i2s_ok)
	{
		int	queued = I2S_AUDIO_RING_SIZE - 1 - i2s_free;

		for (; queued < I2S_TARGET; queued++)
			push_jack (0, 0);
	}
}

static void __not_in_flash_func(dx_audio_core1_task) (void)
{
	pumping = true;
	__dmb ();
	if (!hold)
		pump ();
	__dmb ();
	pumping = false;
}

void dx_audio_hold (void)
{
	hold = true;
	__dmb ();
	while (pumping)
		tight_loop_contents ();
}

void dx_audio_release (void)
{
	__dmb ();
	hold = false;
}

/*
==============================================================================

Mixing (core0)

==============================================================================
*/

// Picks the sink for the display mode and the jack, on core0 (codec I2C). Core1 only
// reads `sink`.
static void apply_route (void)
{
#if DX_LCD
	bool	dvi = true;		// no HDMI
#else
	bool	dvi = video_output_get_dvi_mode ();
#endif
	sink_t	s;

	route_dirty = false;
	if (!jack_ok)
		s = SINK_HDMI;
	else if (HAS_JACK_DETECT)
	{
		s = (dvi || hp_in) ? SINK_JACK : SINK_HDMI;
		// HDMI: the monitor plays, the speaker never does. DVI: the speaker plays unless
		// headphones are plugged in (the codec mutes it for them itself).
		audio_i2s_muteInternalSpeaker (!dvi || hp_in);
	}
	else
		s = dvi ? SINK_JACK : SINK_BOTH;
	if (s != sink)
	{
		sink = s;
		printf ("dx_audio: %s\n", s == SINK_HDMI ? "HDMI"
			: s == SINK_BOTH ? (JACK_IS_PWM ? "HDMI and PWM jack" : "HDMI and I2S")
			: JACK_IS_PWM ? "PWM jack" : !HAS_JACK_DETECT ? "I2S" : hp_in ? "headphones" : "speaker");
	}
}

void dx_audio_display_changed (void)
{
	route_dirty = true;
}

void dx_audio_init (void)
{
	memset (ring, 0, sizeof(ring));
	play_pos = painted_end = 0;
	prev_l = prev_r = 0;

#if HAS_I2S
	dma_channel_claim (I2S_DMA_CHAN);
	i2s_ok = audio_i2s_setup (DX_AUDIO_I2S_DRIVER, OUT_RATE, I2S_DMA_CHAN) != NULL;
#endif
	pwm_audio_init (OUT_RATE);	// the PWM jack's interrupt runs on this core (core0)
	jack_ok = i2s_ok || JACK_IS_PWM;
	if (!jack_ok)
		printf ("dx_audio: no I2S, HDMI only\n");
	else if (!i2s_ok)
		printf ("dx_audio: PWM audio jack\n");
	else if (HAS_JACK_DETECT)
	{
		audio_i2s_muteInternalSpeaker (true);
		audio_i2s_setVolume (14);
		// a headset plugged in at boot arrives as the first poll's CONNECT
	}
	apply_route ();

	dx_display_set_core1_task (dx_audio_core1_task);	// after the frame copy slice
	audio_up = true;
	printf ("dx_audio: %d Hz mix, %d Hz out\n", MIX_RATE, OUT_RATE);
}

// Mixes until the ring holds target frames ahead of the play position, at most max_frames.
// Returns the number of frames mixed.
static int mix_ahead (int target, int max_frames)
{
	uint32_t	end = painted_end;
	int32_t		ahead = (int32_t)(end - play_pos);

	if (ahead < 0)
	{
		// the sink caught up with the mix (core0 stalled): restart from the play position
		end = play_pos;
		ahead = 0;
	}
	int		want = target - ahead;

	if (want <= 0)
		return 0;
	if (want > max_frames)
		want = max_frames;

	int		mixed = want;
	int		prof = dx_prof_enter (DXP_AUDIO);

	// mix straight into the ring: aulib_mix writes interleaved 16-bit L/R, which is
	// the ring's layout (L in bits 0-15, R in bits 16-31)
	while (want > 0)
	{
		uint32_t	idx = end & (RING_FRAMES - 1);
		int			n = (int)(RING_FRAMES - idx);

		if (n > want)
			n = want;
		aulib_mix ((int16_t *)&ring[idx], n);
		end += (uint32_t)n;
		want -= n;
	}
	__dmb ();					// the frames before the new end are in the ring
	painted_end = end;
	dx_prof_leave (prof);
	return mixed;
}

int dx_audio_idle (void)
{
	return audio_up && mix_ahead (IDLE_AHEAD, IDLE_STEP) > 0;
}

void dx_audio_update (void)
{
	if (!audio_up)
		return;
	mix_ahead (MIX_AHEAD, RING_FRAMES);

	if (i2s_ok && HAS_JACK_DETECT)
	{
		enum headphone_toggle_t	ev = tlv320_poll_headphone ();
		if (ev == HP_TOGGLE_CONNECT || ev == HP_TOGGLE_DISCONNECT)
		{
			hp_in = ev == HP_TOGGLE_CONNECT;
			route_dirty = true;
		}
	}
	if (route_dirty)
		apply_route ();
}
