/*
 * Copyright 2026, RenkuOS contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 */


/*!	Audio of the NVIDIA Tegra 2 with a Realtek ALC5632 codec, as on the
	Toshiba AC100 (Compal PAZ00): 16 bit stereo at 44.1 kHz.

	The chain, as Linux sets it up: PLL A (56.448 MHz) / 2.5 gives the codec's
	master clock (512 fs) on the CDEV1 pin and, divided again, the clock of the
	I2S1 controller, which is the bus master; the DAS connects I2S1 to the
	DAP1 pins of the codec. An APB DMA channel feeds the I2S1 transmit FIFO in
	continuous mode, one buffer after the other. The codec, on the first I2C
	bus, is a slave that routes its DAC to the speaker (class D amplifier) and
	the headphones.

	Recording: the codec's digital microphone (next to the camera) or the
	headset microphone of the jack (MIC1) go through its ADC back over the
	same I2S link, into the second FIFO of I2S1 and a third DMA channel.

	The same buffers also go to the S/PDIF controller, through a second DMA
	channel: the HDMI block takes its audio from there (TRM 27.3). Its clock,
	128 fs = 5.6448 MHz, is PLL A out 0 divided by 4, so both outputs run at
	exactly the same rate.
*/


#include <new>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <KernelExport.h>
#include <device_manager.h>
#include <driver_settings.h>
#include <i2c.h>
#include <kernel.h>
#include <lock.h>
#include <util/AutoLock.h>
#include <gpio/tegra.h>
#include <vm/vm.h>

// after the kernel headers: its <Debug.h> keeps their ASSERT
#include <hmulti_audio.h>


#define TRACE_ALWAYS(x...)	dprintf("tegra_audio: " x)

#define TEGRA_AUDIO_DRIVER_MODULE_NAME \
	"drivers/audio/hmulti/tegra_audio/driver_v1"
#define TEGRA_AUDIO_DEVICE_MODULE_NAME \
	"drivers/audio/hmulti/tegra_audio/device_v1"

// clock and reset controller
#define CAR_BASE					0x60006000
// These change single bits, so that the drivers sharing them need no lock.
#define CAR_RST_DEV_SET(bank)		(0x300 + (bank) * 8)
#define CAR_RST_DEV_CLR(bank)		(0x304 + (bank) * 8)
#define CAR_CLK_ENB_SET(bank)		(0x320 + (bank) * 8)
#define CAR_CLK_ENB_CLR(bank)		(0x324 + (bank) * 8)
#define CAR_PLLP_OUTA				0xa4
#define CAR_PLLA_BASE				0xb0
#define CAR_PLLA_OUT				0xb4
#define CAR_PLLA_MISC				0xbc
#define CAR_CLK_SOURCE_I2S1			0x100
#define CLK_SOURCE_I2S_MASTER_CLKEN	(1U << 28)
#define PLL_BASE_BYPASS				(1U << 31)
#define PLL_BASE_ENABLE				(1U << 30)
#define PLL_BASE_LOCK				(1U << 27)
#define PLL_MISC_LOCK_ENABLE		(1U << 18)
#define PLL_MISC_CPCON_SHIFT		8
#define CAR_CLK_SOURCE_SPDIF_OUT	0x108
#define CLOCK_SPDIF					10
#define CLOCK_I2S1					11
#define CLOCK_I2S2					18
#define CLOCK_APBDMA				34
#define CLOCK_CDEV1					94

// pin multiplexing
#define APB_MISC_BASE				0x70000000
#define PINMUX_TRISTATE_A			0x14
#define PINMUX_TRISTATE_CDEV1		(1U << 4)
#define PINMUX_TRISTATE_DAP1		(1U << 7)
#define PINMUX_CTL_C				0x88
#define PINMUX_CDEV1_SHIFT			2		// function 1: PLL A out
#define PINMUX_DAP1_SHIFT			20		// function 0: DAP1

// digital audio switch, in the same page
#define DAS_OFFSET					0xc00
#define DAS_DAP_CTRL_SEL(dap)		(DAS_OFFSET + 0x00 + (dap) * 4)
#define DAS_DAC_INPUT_DATA_CLK_SEL(dac)	(DAS_OFFSET + 0x40 + (dac) * 4)

// I2S1
#define I2S1_BASE					0x70002800
#define I2S2_BASE					0x70002a00
#define I2S_CTRL					0x00
#define I2S_CTRL_FIFO1_ENABLE		(1U << 29)
#define I2S_CTRL_MASTER_ENABLE		(1U << 25)
#define I2S_CTRL_BIT_FORMAT_I2S		(0U << 10)
#define I2S_CTRL_BIT_SIZE_16		(0U << 8)
#define I2S_CTRL_FIFO_FORMAT_PACKED	(7U << 4)
#define I2S_STATUS					0x04
#define I2S_TIMING					0x08
#define I2S_FIFO_SCR				0x0c
#define I2S_FIFO_SCR_FIFO1_CLR		(1U << 8)
#define I2S_FIFO_SCR_FIFO2_CLR		(1U << 12)
#define I2S_CTRL_FIFO2_ENABLE		(1U << 28)
#define I2S_STATUS_FIFO1_RDY		(1U << 31)
#define I2S_FIFO2					0x80
#define I2S_FIFO_SCR_ATN_FOUR_SLOTS	0x11	// both FIFOs
#define I2S_FIFO1					0x40
#define I2S_DMA_REQUEST				2		// APB DMA requester

// S/PDIF, in the same page as I2S1
#define SPDIF_BASE					0x70002400
#define SPDIF_CTRL					0x00
#define SPDIF_CTRL_TX_EN			(1U << 28)
#define SPDIF_CTRL_TC_EN			(1U << 27)	// send the channel status
#define SPDIF_CTRL_PACK				(1U << 14)	// left and right in a word
#define SPDIF_CTRL_BIT_MODE_16		(0U << 12)
#define SPDIF_DATA_FIFO_CSR			0x0c
#define SPDIF_FIFO_TX_CLR			(1U << 7)
#define SPDIF_FIFO_TX_ATN_FOUR_SLOTS	(1U << 5)
#define SPDIF_DATA_OUT				0x40
#define SPDIF_CH_STA_TX(i)			(0x140 + (i) * 4)	// A to F
#define SPDIF_DMA_REQUEST			3

// APB DMA
#define APBDMA_BASE					0x6000a000
#define APBDMA_GENERAL				0x000
#define APBDMA_GENERAL_ENABLE		(1U << 31)
#define APBDMA_IRQ_MASK_SET			0x020
#define APBDMA_CHANNEL				1
#define APBDMA_CHANNEL_OFFSET		(0x1000 + APBDMA_CHANNEL * 0x20)
#define APBDMA_CHANNEL_IRQ			(32 + 104 + APBDMA_CHANNEL)
#define RECORD_DMA_CHANNEL			3
#define RECORD_DMA_CHANNEL_OFFSET	(0x1000 + RECORD_DMA_CHANNEL * 0x20)
#define RECORD_DMA_CHANNEL_IRQ		(32 + 104 + RECORD_DMA_CHANNEL)
#define SPDIF_DMA_CHANNEL			2
#define SPDIF_DMA_CHANNEL_OFFSET	(0x1000 + SPDIF_DMA_CHANNEL * 0x20)
#define SPDIF_DMA_CHANNEL_IRQ		(32 + 104 + SPDIF_DMA_CHANNEL)
#define DMA_CSR						0x00
#define DMA_CSR_ENABLE				(1U << 31)
#define DMA_CSR_IE_EOC				(1U << 30)
#define DMA_CSR_DIR_TO_DEVICE		(1U << 28)
#define DMA_CSR_FLOW				(1U << 21)
#define DMA_CSR_REQ_SEL_SHIFT		16
#define DMA_STATUS					0x04
#define DMA_STATUS_BUSY				(1U << 31)
#define DMA_STATUS_EOC				(1U << 30)
#define DMA_AHB_PTR					0x10
#define DMA_AHB_SEQ					0x14
#define DMA_AHB_SEQ_INTR_ENABLE		(1U << 31)
#define DMA_AHB_SEQ_BUS_WIDTH_32	(2U << 28)
#define DMA_AHB_SEQ_BURST_4			(5U << 24)
#define DMA_APB_PTR					0x18
#define DMA_APB_SEQ					0x1c
#define DMA_APB_SEQ_BUS_WIDTH_32	(2U << 28)
#define DMA_APB_SEQ_WRAP_WORD_1		(1U << 16)

// GPIO controller: the headphone jack switch is on GPIO W2, high while a
// plug is in (nvidia,hp-det-gpios of the PAZ00 device tree)
#define GPIO_BASE					0x6000d000
#define GPIO_PORT_OFFSET(port)		(((port) / 4) * 0x80 + ((port) % 4) * 4)
#define GPIO_CNF					0x00
#define GPIO_OE						0x10
#define GPIO_IN						0x30
#define GPIO_MSK_CNF				0x800
#define GPIO_MSK_OE					0x810
#define GPIO_PORT_W					22
#define HP_DETECT_BIT				(1U << 2)
// the HDMI hot plug line, GPIO N7 (the tegra_dc driver makes it a GPIO)
#define GPIO_PORT_N					13
#define HDMI_DETECT_BIT				(1U << 7)
#define HP_POLL_INTERVAL			250000
	// without the GPIO interrupts
#define HP_CHECK_INTERVAL			10000000
	// with them, a check now and then all the same
#define HP_SETTLE_TIME				50000
	// for the contacts of the jack to settle after a change
#define HP_DETECT_PIN				(22 * 8 + 2)	// W2
#define HDMI_DETECT_PIN				(13 * 8 + 7)	// N7

// Realtek ALC5632
#define ALC5632_RESET				0x00
#define ALC5632_SPK_OUT_VOL			0x02
#define ALC5632_HP_OUT_VOL			0x04
#define ALC5632_STEREO_DAC_IN_VOL	0x0c
#define ALC5632_MIC_VOL				0x0e
#define ALC5632_ADC_REC_GAIN		0x12	// left 12-8, right 4-0
#define ALC5632_ADC_REC_MIXER		0x14	// mutes: MIC1 bits 14 and 6
#define ALC5632_I2S_OUT_CTL			0x1a	// bit 5: 0 = the stereo ADC
#define ALC5632_MIC_CTRL			0x22	// MIC1 boost bits 11-10
#define ALC5632_DIGI_BOOST_CTRL		0x24	// digital microphone
#define ALC5632_MIC_ROUTING_CTRL	0x10
#define ALC5632_OUTPUT_MIXER_CTRL	0x1c
#define ALC5632_PWR_DOWN_CTRL_STATUS	0x26
#define ALC5632_DAI_CONTROL			0x34
#define ALC5632_PWR_MANAG_ADD1		0x3a
#define ALC5632_PWR_MANAG_ADD2		0x3c
#define ALC5632_PWR_MANAG_ADD3		0x3e
#define ALC5632_GPCR1				0x40
#define ALC5632_MISC_CTRL			0x5e
#define ALC5632_DAC_CLK_CTRL1		0x60
#define ALC5632_HID_CTRL_INDEX		0x6a
#define ALC5632_HID_CTRL_DATA		0x6c
#define ALC5632_VENDOR_ID1			0x7c
#define ALC5632_VENDOR_ID2			0x7e

#define SAMPLE_RATE					44100
#define FRAME_SIZE					4		// 16 bit stereo
#define BUFFER_COUNT				2
#define DEFAULT_BUFFER_FRAMES		1024
#define MAX_BUFFER_FRAMES			8192	// the DMA does at most 64 KB


struct tegra_audio {
	device_node*			node;
	i2c_device_interface*	i2c;
	i2c_device				i2cCookie;

	area_id					carArea;
	volatile uint8*			car;
	area_id					miscArea;
	volatile uint8*			misc;		// pin multiplexing and DAS
	area_id					i2sArea;
	volatile uint8*			i2s;
	area_id					dmaArea;
	volatile uint8*			dma;		// controller
	volatile uint8*			channel;	// our channel in it
	volatile uint8*			spdif;
	volatile uint8*			spdifChannel;
	bool					spdifEnabled;
	bool					spdifInterruptInstalled;
	int32					spdifPlaying;
	int64					i2sBuffersDone;		// buffers each channel is
	int64					spdifBuffersDone;	// through with

	mutex					lock;
	bool					opened;
	bool					running;
	bool					codecAsleep;	// powered down while stopped
	uint16					codecPower[3];	// its power registers then
	bool					interruptInstalled;

	area_id					bufferArea;
	uint8*					buffers;
	phys_addr_t				buffersPhysical;
	uint32					bufferFrames;
	uint32					bufferCount;

	spinlock				interruptLock;
	sem_id					bufferReadySem;
	int32					playing;	// the buffer the DMA is reading
	int64					framesPlayed;
	bigtime_t				realTime;
	bool					clocksEnabled;

	area_id					gpioArea;
	volatile uint8*			gpioPort;	// the registers of port W
	volatile uint8*			hdmiPort;	// and of port N
	thread_id				jackThread;
	volatile bool			quitJackThread;
	sem_id					jackSem;		// released on a jack change
	tegra_gpio_interface*	gpio;			// for the jack interrupts
	bool					jackInterrupts;
	int32					headphones;	// -1 not known yet
	int32					hdmi;		// -1 not known yet
	bool					hdmiMutesSpeaker;

	// the mixer controls (Media preferences, Cortex): attenuation of the
	// left and right channel in 1.5 dB steps (0 - 31), mute by the user
	uint8					recordLevel[2];		// ADC gain, -16.5 dB + 1.5 dB n
	uint8					micBoost;			// in steps of 6 dB (0 - 7)
	int32					inputSource;
		// 0 digital, 1 headset microphone
	volatile uint8*			recordChannel;
	bool					recordInterruptInstalled;
	int32					recording;			// the buffer the DMA fills
	int64					framesRecorded;
	bigtime_t				recordTime;
	sem_id					recordReadySem;		// released per record buffer
	int64					recordBuffersDone;
	int64					recordBuffersReported;	// by buffer_exchange()
	uint8					speakerLevel[2];
	uint8					headphoneLevel[2];
	bool					speakerMuted;
	bool					headphonesMuted;
};


struct tegra_audio_cookie {
	tegra_audio*	audio;
};


static device_manager_info* sDeviceManager;


static inline uint32
read32(volatile uint8* base, uint32 offset)
{
	return *(volatile uint32*)(base + offset);
}


static inline void
write32(volatile uint8* base, uint32 offset, uint32 value)
{
	*(volatile uint32*)(base + offset) = value;
}


static area_id
map_registers(const char* name, phys_addr_t address, volatile uint8** _base)
{
	void* base;
	area_id area = map_physical_memory(name, address, B_PAGE_SIZE,
		B_ANY_KERNEL_ADDRESS, B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA, &base);
	if (area >= B_OK)
		*_base = (volatile uint8*)base;
	return area;
}


//	#pragma mark - codec


static status_t
codec_write(tegra_audio* audio, uint8 reg, uint16 value)
{
	uint8 data[2] = { (uint8)(value >> 8), (uint8)value };
	status_t status = audio->i2c->acquire_bus(audio->i2cCookie);
	if (status != B_OK)
		return status;
	status = audio->i2c->exec_command(audio->i2cCookie, I2C_OP_WRITE_STOP,
		&reg, 1, data, 2);
	audio->i2c->release_bus(audio->i2cCookie);
	if (status != B_OK)
		TRACE_ALWAYS("codec write %#x: %s\n", reg, strerror(status));
	return status;
}


static status_t
codec_read(tegra_audio* audio, uint8 reg, uint16* _value)
{
	uint8 data[2];
	status_t status = audio->i2c->acquire_bus(audio->i2cCookie);
	if (status != B_OK)
		return status;
	status = audio->i2c->exec_command(audio->i2cCookie, I2C_OP_READ_STOP,
		&reg, 1, data, 2);
	audio->i2c->release_bus(audio->i2cCookie);
	if (status == B_OK)
		*_value = (data[0] << 8) | data[1];
	return status;
}


static void
codec_update(tegra_audio* audio, uint8 reg, uint16 mask, uint16 value)
{
	uint16 old;
	if (codec_read(audio, reg, &old) == B_OK)
		codec_write(audio, reg, (old & ~mask) | (value & mask));
}


/*!	As Linux's alc5632 driver with the PAZ00 machine driver sets it up for
	playback: slave, I2S, 16 bit, the system clock straight from MCLK (512 fs),
	then the bias as for SND_SOC_BIAS_ON and the DAPM path from the DAC to
	the speaker and to the headphones.
*/
static status_t
codec_init(tegra_audio* audio)
{
	uint16 vendor = 0, id = 0;
	status_t status = codec_read(audio, ALC5632_VENDOR_ID1, &vendor);
	if (status == B_OK)
		status = codec_read(audio, ALC5632_VENDOR_ID2, &id);
	TRACE_ALWAYS("codec id %#06x %#06x: %s\n", vendor, id, strerror(status));
	if (status != B_OK)
		return status;
	if (vendor != 0x10ec || (id >> 8) != 0x5c)
		return B_DEVICE_NOT_FOUND;

	codec_write(audio, ALC5632_RESET, 0x59b4);
	snooze(10000);

	// slave, I2S, 16 bit; system clock from MCLK, 512 fs
	codec_write(audio, ALC5632_DAI_CONTROL, 1U << 15);
	codec_update(audio, ALC5632_GPCR1, 1U << 15, 0);
	codec_write(audio, ALC5632_DAC_CLK_CTRL1, 0x3075);

	// bias on, with the headphone depop sequence
	codec_update(audio, ALC5632_PWR_MANAG_ADD1, 1U << 6, 1U << 6);
		// soft generator
	codec_update(audio, ALC5632_PWR_MANAG_ADD3, 1U << 1, 1U << 1);
	codec_update(audio, ALC5632_MISC_CTRL, 1U << 8, 1U << 8);
		// depop mode 2
	codec_update(audio, ALC5632_PWR_DOWN_CTRL_STATUS, 0xef00, 0);
	snooze(500000);
	codec_update(audio, ALC5632_PWR_MANAG_ADD2, 1U << 13, 1U << 13);
		// VREF
	codec_update(audio, ALC5632_PWR_MANAG_ADD1, 0x0343, 0x0343);
		// DAC reference, soft generator, headphone amplifiers, main bias
	codec_update(audio, ALC5632_MISC_CTRL, 1U << 8, 0);

	// DACs into the speaker mixer and the headphone mixers (the switches mute
	// when set)
	codec_update(audio, ALC5632_MIC_ROUTING_CTRL, 0x000e, 0);
	// speaker: N output RP/+R, class AB amplifier, from the headphone
	// mixers, as the Android port of the AC100 routes it; headphones from
	// their mixers
	codec_write(audio, ALC5632_OUTPUT_MIXER_CTRL, 0x4708);

	// power: DAC channels, I2S, speaker amplifier; DAC clocks, mixers;
	// speaker and headphone outputs
	codec_update(audio, ALC5632_PWR_MANAG_ADD1, 0xcc00, 0xcc00);
	codec_update(audio, ALC5632_PWR_MANAG_ADD2, 0x0338, 0x0338);
	// the class AB amplifier
	codec_update(audio, ALC5632_PWR_MANAG_ADD2, 3U << 14, 1U << 15);
	codec_update(audio, ALC5632_PWR_MANAG_ADD3, 0x3c00, 0x3c00);

	// volumes (0 is the loudest, steps of 1.5 dB) and unmute
	codec_write(audio, ALC5632_SPK_OUT_VOL, 0x0404);
	codec_write(audio, ALC5632_HP_OUT_VOL, 0x0404);
	codec_write(audio, ALC5632_STEREO_DAC_IN_VOL, 0x1010);
	codec_update(audio, ALC5632_MISC_CTRL, 0x00c0, 0);

	static const uint8 kShown[] = { 0x02, 0x04, 0x0c, 0x10, 0x1c, 0x26, 0x34,
		0x3a, 0x3c, 0x3e, 0x40, 0x5e, 0x60 };
	char text[256];
	size_t length = 0;
	for (uint32 i = 0; i < B_COUNT_OF(kShown); i++) {
		uint16 value = 0;
		codec_read(audio, kShown[i], &value);
		length += snprintf(text + length, sizeof(text) - length, " %02x=%04x",
			kShown[i], value);
	}
	TRACE_ALWAYS("codec:%s\n", text);
	return B_OK;
}


/*!	The ADC records the digital microphone or the headset one (MIC1, with
	its bias), as the PAZ00 routing of Linux has them; its gain is the
	record level. Called with the lock held.
*/
static void
set_input(tegra_audio* audio)
{
	bool digital = audio->inputSource == 0;
	uint8 boost = audio->micBoost & 7;

	// the gain of the ADC: 5 bits per channel
	uint16 gain;
	if (codec_read(audio, ALC5632_ADC_REC_GAIN, &gain) == B_OK) {
		gain = (gain & ~0x1f1f) | ((audio->recordLevel[0] & 0x1f) << 8)
			| (audio->recordLevel[1] & 0x1f);
		codec_write(audio, ALC5632_ADC_REC_GAIN, gain);
	}
	// the stereo ADC on the I2S output
	codec_update(audio, ALC5632_I2S_OUT_CTL, 1U << 5, 0);

	if (digital) {
		// digital microphone on with its pre-filter, into both ADC channels
		// (the routing bits mute when set), its boost in steps of 6 dB.
		// Without the pre-filter the ADC gets the raw stream: it records
		// a level stuck near full scale instead of the microphone (the
		// Android port of the AC100 turns it on too)
		codec_write(audio, ALC5632_DIGI_BOOST_CTRL,
			(1U << 15) | (1U << 12) | boost);
		codec_write(audio, ALC5632_ADC_REC_MIXER, 0x7f7f);
		if (!audio->codecAsleep) {
			codec_update(audio, ALC5632_PWR_MANAG_ADD1, 1U << 3, 0);
			codec_update(audio, ALC5632_PWR_MANAG_ADD2, 0x00c3, 0x00c0);
			codec_update(audio, ALC5632_PWR_MANAG_ADD3, 1U << 3, 0);
		}
	} else {
		// MIC1 with its bias and boost (0, 20, 30 or 40 dB) into the record
		// mixers
		uint16 micBoost = boost == 0 ? 0 : boost <= 3 ? 1 : boost <= 5 ? 2 : 3;
		codec_write(audio, ALC5632_DIGI_BOOST_CTRL, 0x00c0);
		codec_update(audio, ALC5632_MIC_CTRL, 3U << 10, micBoost << 10);
		codec_write(audio, ALC5632_ADC_REC_MIXER,
			0x7f7f & ~((1U << 14) | (1U << 6)));
		if (!audio->codecAsleep) {
			codec_update(audio, ALC5632_PWR_MANAG_ADD1, 1U << 3, 1U << 3);
			codec_update(audio, ALC5632_PWR_MANAG_ADD2, 0x00c3, 0x00c3);
			codec_update(audio, ALC5632_PWR_MANAG_ADD3, 0x000a, 0x000a);
		}
	}
	TRACE_ALWAYS("recording the %s microphone, gain %u, boost %u\n",
		digital ? "built-in" : "headset", audio->recordLevel[0], boost);
}


/*!	A volume register of the ALC5632: attenuation of the left channel in
	bits 12-8 and of the right one in bits 4-0, mutes in bits 15 and 7.
*/
static uint16
codec_volume(const uint8* level, bool mute)
{
	return (mute ? 0x8080 : 0) | ((level[0] & 0x1f) << 8) | (level[1] & 0x1f);
}


/*!	The speaker is off while headphones are plugged in, as the PAZ00 machine
	driver of Linux does with its jack and the "Int Spk" pin, and while an
	HDMI screen is (the sound goes there through S/PDIF), or when the user
	muted it. Called with the lock held.
*/
static void
set_outputs(tegra_audio* audio)
{
	bool hdmi = audio->hdmi > 0 && audio->hdmiMutesSpeaker
		&& audio->spdifEnabled;
	bool mute = audio->headphones > 0 || hdmi || audio->speakerMuted;
	codec_write(audio, ALC5632_SPK_OUT_VOL,
		codec_volume(audio->speakerLevel, mute));
	codec_write(audio, ALC5632_HP_OUT_VOL,
		codec_volume(audio->headphoneLevel, audio->headphonesMuted));
	TRACE_ALWAYS("headphones %s, HDMI %s, speaker %s\n",
		audio->headphones > 0 ? "plugged in" : "unplugged",
		audio->hdmi > 0 ? "plugged in" : "unplugged", mute ? "muted" : "on");
}


/*!	A change on the headphone or HDMI line: wakes the jack thread up. Runs
	in interrupt context.
*/
static void
jack_interrupt(uint32 pin, void* data)
{
	tegra_audio* audio = (tegra_audio*)data;
	release_sem_etc(audio->jackSem, 1, B_DO_NOT_RESCHEDULE);
}


static status_t
jack_thread(void* data)
{
	tegra_audio* audio = (tegra_audio*)data;
	while (!audio->quitJackThread) {
		if (audio->jackInterrupts) {
			// a change, or a check now and then; the codec is set through
			// I2C, which may sleep, so not from the interrupt
			if (acquire_sem_etc(audio->jackSem, 1, B_RELATIVE_TIMEOUT,
					HP_CHECK_INTERVAL) == B_OK) {
				snooze(HP_SETTLE_TIME);
				// the bounces of the contacts are one change
				int32 count;
				if (get_sem_count(audio->jackSem, &count) == B_OK && count > 0)
					acquire_sem_etc(audio->jackSem, count, 0, 0);
			}
			if (audio->quitJackThread)
				break;
		}

		int32 plugged = (read32(audio->gpioPort, GPIO_IN) & HP_DETECT_BIT) != 0;
		int32 hdmi = (read32(audio->hdmiPort, GPIO_IN) & HDMI_DETECT_BIT) != 0;
		if (plugged != audio->headphones || hdmi != audio->hdmi) {
			MutexLocker locker(audio->lock);
			audio->headphones = plugged;
			audio->hdmi = hdmi;
			set_outputs(audio);
		}
		if (!audio->jackInterrupts)
			snooze(HP_POLL_INTERVAL);
	}
	return B_OK;
}


static void stop_jack_interrupts(tegra_audio* audio);


/*!	Interrupts on both lines, through the Tegra GPIO module; without them
	the lines are polled.
*/
static void
start_jack_interrupts(tegra_audio* audio)
{
	audio->jackSem = create_sem(0, "tegra audio jack");
	if (audio->jackSem < B_OK)
		return;
	if (get_module(TEGRA_GPIO_MODULE_NAME, (module_info**)&audio->gpio)
			!= B_OK) {
		audio->gpio = NULL;
		return;
	}
	// the HDMI line belongs to the display driver, which only reads it
	if (audio->gpio->acquire(HP_DETECT_PIN, "tegra_audio") != B_OK
		|| audio->gpio->acquire(HDMI_DETECT_PIN, "tegra_audio") != B_OK
		|| audio->gpio->set_interrupt(HP_DETECT_PIN,
			TEGRA_GPIO_INTERRUPT_ANY_CHANGE, jack_interrupt, audio) != B_OK
		|| audio->gpio->set_interrupt(HDMI_DETECT_PIN,
			TEGRA_GPIO_INTERRUPT_ANY_CHANGE, jack_interrupt, audio) != B_OK) {
		TRACE_ALWAYS("no jack interrupts, polling the lines\n");
		stop_jack_interrupts(audio);
		return;
	}
	audio->jackInterrupts = true;
}


static void
stop_jack_interrupts(tegra_audio* audio)
{
	audio->jackInterrupts = false;
	if (audio->gpio != NULL) {
		audio->gpio->release(HP_DETECT_PIN, "tegra_audio");
		audio->gpio->release(HDMI_DETECT_PIN, "tegra_audio");
		put_module(TEGRA_GPIO_MODULE_NAME);
		audio->gpio = NULL;
	}
}


static void
start_jack_detection(tegra_audio* audio)
{
	audio->gpioArea = map_registers("tegra gpio", GPIO_BASE, &audio->gpioPort);
	if (audio->gpioArea < B_OK)
		return;
	audio->hdmiPort = audio->gpioPort + GPIO_PORT_OFFSET(GPIO_PORT_N);
	audio->gpioPort += GPIO_PORT_OFFSET(GPIO_PORT_W);

	// a GPIO, as an input; the masked writes leave the other pins of
	// port W alone
	write32(audio->gpioPort, GPIO_MSK_OE, (HP_DETECT_BIT << 8));
	write32(audio->gpioPort, GPIO_MSK_CNF,
		(HP_DETECT_BIT << 8) | HP_DETECT_BIT);

	audio->headphones = -1;
	audio->hdmi = -1;
	start_jack_interrupts(audio);
	audio->jackThread = spawn_kernel_thread(jack_thread, "tegra audio jack",
		B_LOW_PRIORITY, audio);
	if (audio->jackThread >= B_OK)
		resume_thread(audio->jackThread);
}


//	#pragma mark - Tegra side


/*!	The source (bits 31-30) and the divisor in 7.1 fixed point (bits 7-0)
	of an I2S CLK_SOURCE register, with the master clock enabled: without
	it the controller does not shift anything out as the master.
*/
static inline uint32
i2s_clock_source(uint32 value, uint32 source, uint32 divisor)
{
	return (value & ~((3U << 30) | 0xff)) | (source << 30)
		| CLK_SOURCE_I2S_MASTER_CLKEN | (2 * (divisor - 1));
}


static void
set_clock(tegra_audio* audio, uint32 clock, bool enable)
{
	uint32 bank = clock / 32;
	write32(audio->car, enable ? CAR_CLK_ENB_SET(bank) : CAR_CLK_ENB_CLR(bank),
		1U << (clock % 32));
}


static void
set_reset(tegra_audio* audio, uint32 clock, bool reset)
{
	uint32 bank = clock / 32;
	write32(audio->car, reset ? CAR_RST_DEV_SET(bank) : CAR_RST_DEV_CLR(bank),
		1U << (clock % 32));
}


/*!	PLL A at 56.448 MHz from PLL P out 1 (28.8 MHz), its output 0 at
	22.5792 MHz (512 x 44.1 kHz) for the codec on CDEV1, I2S1 at 2.8224 MHz
	(twice its bit clock) from it.
*/
static status_t
setup_clocks(tegra_audio* audio)
{
	uint32 pllpOutA = read32(audio->car, CAR_PLLP_OUTA);
	if ((pllpOutA & 0xffff) != ((13 << 8) | 7)) {
		// out 1: 216 MHz / 7.5, override, clock enable, out of reset
		write32(audio->car, CAR_PLLP_OUTA,
			(pllpOutA & 0xffff0000) | (13 << 8) | 7);
	}

	uint32 base = read32(audio->car, CAR_PLLA_BASE);
	uint32 wanted = (49 << 8) | 25;		// N = 49, M = 25, P = 1
	if ((base & PLL_BASE_ENABLE) == 0 || (base & PLL_BASE_BYPASS) != 0
		|| (base & 0x7fff1f) != wanted) {
		write32(audio->car, CAR_PLLA_BASE, PLL_BASE_BYPASS | wanted);
		uint32 misc = read32(audio->car, CAR_PLLA_MISC);
		misc &= ~(0xfU << PLL_MISC_CPCON_SHIFT);
		write32(audio->car, CAR_PLLA_MISC, misc | (1 << PLL_MISC_CPCON_SHIFT)
			| PLL_MISC_LOCK_ENABLE);
		write32(audio->car, CAR_PLLA_BASE,
			PLL_BASE_BYPASS | PLL_BASE_ENABLE | wanted);
		bigtime_t timeout = system_time() + 2000;
		while ((read32(audio->car, CAR_PLLA_BASE) & PLL_BASE_LOCK) == 0
			&& system_time() < timeout) {
			spin(10);
		}
		write32(audio->car, CAR_PLLA_BASE, PLL_BASE_ENABLE | wanted);
	}
	// out 0: divided by 2.5 (2 * (2.5 - 1) in 7.1 fixed point), enabled
	write32(audio->car, CAR_PLLA_OUT, (3 << 8) | 3);

	// I2S1 from PLL A out 0, divided by 8; only the source and the divisor
	// are ours to change, the other bits keep their reset values
	set_clock(audio, CLOCK_I2S1, true);
	audio->clocksEnabled = true;
	uint32 i2sSource = read32(audio->car, CAR_CLK_SOURCE_I2S1);
	write32(audio->car, CAR_CLK_SOURCE_I2S1,
		i2s_clock_source(i2sSource, 0, 8));
	set_reset(audio, CLOCK_I2S1, true);
	spin(10);
	set_reset(audio, CLOCK_I2S1, false);

	// the codec's master clock
	set_clock(audio, CLOCK_CDEV1, true);

	set_clock(audio, CLOCK_APBDMA, true);
	set_reset(audio, CLOCK_APBDMA, false);

	TRACE_ALWAYS("clocks: PLL P out A %#" B_PRIx32 " -> %#" B_PRIx32
		", PLL A %#" B_PRIx32 " -> %#" B_PRIx32 " (misc %#" B_PRIx32
		"), out %#" B_PRIx32 ", I2S1 %#" B_PRIx32 " -> %#" B_PRIx32 "\n",
		pllpOutA, read32(audio->car, CAR_PLLP_OUTA), base,
		read32(audio->car, CAR_PLLA_BASE), read32(audio->car, CAR_PLLA_MISC),
		read32(audio->car, CAR_PLLA_OUT), i2sSource,
		read32(audio->car, CAR_CLK_SOURCE_I2S1));
	return (read32(audio->car, CAR_PLLA_BASE) & PLL_BASE_LOCK) != 0
		? B_OK : B_TIMED_OUT;
}


static void
setup_pins_and_das(tegra_audio* audio)
{
	uint32 tristate = read32(audio->misc, PINMUX_TRISTATE_A);
	uint32 mux = read32(audio->misc, PINMUX_CTL_C);
	write32(audio->misc, PINMUX_CTL_C, (mux
		& ~((3U << PINMUX_CDEV1_SHIFT) | (3U << PINMUX_DAP1_SHIFT)))
		| (1U << PINMUX_CDEV1_SHIFT));
	write32(audio->misc, PINMUX_TRISTATE_A,
		tristate & ~(PINMUX_TRISTATE_CDEV1 | PINMUX_TRISTATE_DAP1));

	// DAP1 <-> DAC1 (I2S1)
	uint32 dap = read32(audio->misc, DAS_DAP_CTRL_SEL(0));
	uint32 dac = read32(audio->misc, DAS_DAC_INPUT_DATA_CLK_SEL(0));
	write32(audio->misc, DAS_DAP_CTRL_SEL(0), 0);
	write32(audio->misc, DAS_DAC_INPUT_DATA_CLK_SEL(0), 0);

	TRACE_ALWAYS("pins: tristate %#" B_PRIx32 " -> %#" B_PRIx32 ", mux %#"
		B_PRIx32 " -> %#" B_PRIx32 "; DAS: DAP1 %#" B_PRIx32 ", DAC1 %#"
		B_PRIx32 "\n", tristate, read32(audio->misc, PINMUX_TRISTATE_A), mux,
		read32(audio->misc, PINMUX_CTL_C), dap, dac);
}


static void
setup_i2s(tegra_audio* audio)
{
	write32(audio->i2s, I2S_CTRL, I2S_CTRL_MASTER_ENABLE
		| I2S_CTRL_BIT_FORMAT_I2S | I2S_CTRL_BIT_SIZE_16
		| I2S_CTRL_FIFO_FORMAT_PACKED);
	// bit clock count per channel: 2.8224 MHz / (2 * 44.1 kHz) - 1
	write32(audio->i2s, I2S_TIMING, 31);
	write32(audio->i2s, I2S_FIFO_SCR, I2S_FIFO_SCR_ATN_FOUR_SLOTS);
}


/*!	S/PDIF output at 44.1 kHz, 16 bit stereo packed in one word per frame
	as in the buffers: PLL A out 0 (22.5792 MHz) divided by 4.
*/
static void
setup_spdif(tegra_audio* audio)
{
	// source 0 is PLL A out 0; the divisor is 7.1 fixed point, minus 1
	write32(audio->car, CAR_CLK_SOURCE_SPDIF_OUT, 2 * (4 - 1));
	set_clock(audio, CLOCK_SPDIF, true);
	set_reset(audio, CLOCK_SPDIF, true);
	spin(10);
	set_reset(audio, CLOCK_SPDIF, false);

	// Consumer channel status of linear PCM at 44.1 kHz (sample frequency
	// code 0 in bits 27-24 of the first word), as the NVIDIA driver sends
	for (int32 i = 0; i < 6; i++)
		write32(audio->spdif, SPDIF_CH_STA_TX(i), 0);
	write32(audio->spdif, SPDIF_CTRL, SPDIF_CTRL_PACK
		| SPDIF_CTRL_BIT_MODE_16);
	write32(audio->spdif, SPDIF_DATA_FIFO_CSR, SPDIF_FIFO_TX_ATN_FOUR_SLOTS);
}


//	#pragma mark - DMA


static inline phys_addr_t
buffer_physical(tegra_audio* audio, int32 index)
{
	return audio->buffersPhysical
		+ (phys_addr_t)index * audio->bufferFrames * FRAME_SIZE;
}


/*!	The record buffers follow the playback ones in the same area. */
static inline phys_addr_t
record_physical(tegra_audio* audio, int32 index)
{
	return buffer_physical(audio, audio->bufferCount + index);
}


static int32
record_dma_interrupt(void* data)
{
	tegra_audio* audio = (tegra_audio*)data;
	uint32 status = read32(audio->recordChannel, DMA_STATUS);
	if ((status & DMA_STATUS_EOC) == 0)
		return B_UNHANDLED_INTERRUPT;
	write32(audio->recordChannel, DMA_STATUS, status);

	acquire_spinlock(&audio->interruptLock);
	audio->recording = (audio->recording + 1) % audio->bufferCount;
	write32(audio->recordChannel, DMA_AHB_PTR, record_physical(audio,
		(audio->recording + 1) % audio->bufferCount));
	audio->framesRecorded += audio->bufferFrames;
	audio->recordTime = system_time();
	audio->recordBuffersDone++;
	release_spinlock(&audio->interruptLock);

	release_sem_etc(audio->recordReadySem, 1, B_DO_NOT_RESCHEDULE);
	return B_INVOKE_SCHEDULER;
}


static int32
dma_interrupt(void* data)
{
	tegra_audio* audio = (tegra_audio*)data;
	uint32 status = read32(audio->channel, DMA_STATUS);
	if ((status & DMA_STATUS_EOC) == 0)
		return B_UNHANDLED_INTERRUPT;
	write32(audio->channel, DMA_STATUS, status);
		// clears the end of count

	acquire_spinlock(&audio->interruptLock);
	// the DMA went on with the buffer programmed as the next one; the one
	// after it is the one that just finished
	audio->playing = (audio->playing + 1) % audio->bufferCount;
	write32(audio->channel, DMA_AHB_PTR, buffer_physical(audio,
		(audio->playing + 1) % audio->bufferCount));
	audio->framesPlayed += audio->bufferFrames;
	audio->realTime = system_time();
	// The buffer just finished goes back to the media server, which fills
	// it at once: with S/PDIF, only when that channel is through with it too
	audio->i2sBuffersDone++;
	bool release = !audio->spdifEnabled
		|| audio->spdifBuffersDone >= audio->i2sBuffersDone;
	release_spinlock(&audio->interruptLock);

	if (!release)
		return B_HANDLED_INTERRUPT;
	release_sem_etc(audio->bufferReadySem, 1, B_DO_NOT_RESCHEDULE);
	return B_INVOKE_SCHEDULER;
}


/*!	The S/PDIF channel follows the buffers on its own: it only needs the
	address of the buffer after the one it just started.
*/
static int32
spdif_dma_interrupt(void* data)
{
	tegra_audio* audio = (tegra_audio*)data;
	uint32 status = read32(audio->spdifChannel, DMA_STATUS);
	if ((status & DMA_STATUS_EOC) == 0)
		return B_UNHANDLED_INTERRUPT;
	write32(audio->spdifChannel, DMA_STATUS, status);

	acquire_spinlock(&audio->interruptLock);
	audio->spdifPlaying = (audio->spdifPlaying + 1) % audio->bufferCount;
	write32(audio->spdifChannel, DMA_AHB_PTR, buffer_physical(audio,
		(audio->spdifPlaying + 1) % audio->bufferCount));
	// I2S got there first: the buffer goes back now
	audio->spdifBuffersDone++;
	bool release = audio->spdifBuffersDone <= audio->i2sBuffersDone;
	release_spinlock(&audio->interruptLock);

	if (!release)
		return B_HANDLED_INTERRUPT;
	release_sem_etc(audio->bufferReadySem, 1, B_DO_NOT_RESCHEDULE);
	return B_INVOKE_SCHEDULER;
}


static void
start_spdif_dma(tegra_audio* audio)
{
	audio->spdifPlaying = 0;
	audio->spdifBuffersDone = 0;
	write32(audio->dma, APBDMA_IRQ_MASK_SET, 1U << SPDIF_DMA_CHANNEL);

	volatile uint8* channel = audio->spdifChannel;
	uint32 csr = DMA_CSR_DIR_TO_DEVICE | DMA_CSR_FLOW | DMA_CSR_IE_EOC
		| (SPDIF_DMA_REQUEST << DMA_CSR_REQ_SEL_SHIFT)
		| ((audio->bufferFrames * FRAME_SIZE - 4) & 0xfffc);
	write32(channel, DMA_CSR, csr);
	write32(channel, DMA_STATUS, read32(channel, DMA_STATUS));
	write32(channel, DMA_APB_SEQ,
		DMA_APB_SEQ_BUS_WIDTH_32 | DMA_APB_SEQ_WRAP_WORD_1);
	write32(channel, DMA_APB_PTR, SPDIF_BASE + SPDIF_DATA_OUT);
	write32(channel, DMA_AHB_SEQ, DMA_AHB_SEQ_INTR_ENABLE
		| DMA_AHB_SEQ_BUS_WIDTH_32 | DMA_AHB_SEQ_BURST_4);
	write32(channel, DMA_AHB_PTR, buffer_physical(audio, 0));
	write32(audio->spdif, SPDIF_DATA_FIFO_CSR,
		SPDIF_FIFO_TX_ATN_FOUR_SLOTS | SPDIF_FIFO_TX_CLR);
	write32(channel, DMA_CSR, csr | DMA_CSR_ENABLE);
	write32(channel, DMA_AHB_PTR,
		buffer_physical(audio, 1 % audio->bufferCount));
}


/*!	While nothing plays through the internal output (the stream is stopped,
	as when the sound goes to Bluetooth speakers), the codec's amplifiers,
	mixers and converters are powered down: about 65 mW. Called with the
	lock held.
*/
static void
codec_sleep(tegra_audio* audio)
{
	if (audio->codecAsleep)
		return;

	static const uint8 kPower[] = { ALC5632_PWR_MANAG_ADD1,
		ALC5632_PWR_MANAG_ADD2, ALC5632_PWR_MANAG_ADD3 };
	for (uint32 i = 0; i < B_COUNT_OF(kPower); i++) {
		if (codec_read(audio, kPower[i], &audio->codecPower[i]) != B_OK)
			return;
	}
	// the outputs first, the references last
	codec_write(audio, ALC5632_PWR_MANAG_ADD3, 0);
	codec_write(audio, ALC5632_PWR_MANAG_ADD2, 0);
	codec_write(audio, ALC5632_PWR_MANAG_ADD1, 0);
	audio->codecAsleep = true;
}


/*!	Powers the codec up again as codec_init() does, with the depop sequence
	of the headphone amplifiers, then as it was. Called with the lock held.
*/
static void
codec_wake(tegra_audio* audio)
{
	if (!audio->codecAsleep)
		return;

	codec_update(audio, ALC5632_PWR_MANAG_ADD1, 1U << 6, 1U << 6);
	codec_update(audio, ALC5632_PWR_MANAG_ADD3, 1U << 1, 1U << 1);
	codec_update(audio, ALC5632_MISC_CTRL, 1U << 8, 1U << 8);
	snooze(100000);
	codec_update(audio, ALC5632_PWR_MANAG_ADD2, 1U << 13, 1U << 13);
	codec_write(audio, ALC5632_PWR_MANAG_ADD1, audio->codecPower[0]);
	codec_write(audio, ALC5632_PWR_MANAG_ADD2, audio->codecPower[1]);
	codec_write(audio, ALC5632_PWR_MANAG_ADD3, audio->codecPower[2]);
	codec_update(audio, ALC5632_MISC_CTRL, 1U << 8, 0);
	audio->codecAsleep = false;

	// the input may have been changed meanwhile
	set_input(audio);
}


static void
start_playback(tegra_audio* audio)
{
	if (audio->running)
		return;

	codec_wake(audio);

	audio->playing = 0;
	audio->i2sBuffersDone = 0;
	audio->framesPlayed = 0;
	audio->realTime = system_time();
	// what is left of a stream that was stopped would be taken for its buffers
	while (acquire_sem_etc(audio->bufferReadySem, 1, B_RELATIVE_TIMEOUT, 0)
			== B_OK) {
	}

	write32(audio->dma, APBDMA_GENERAL, APBDMA_GENERAL_ENABLE);
	write32(audio->dma, APBDMA_IRQ_MASK_SET, 1U << APBDMA_CHANNEL);

	uint32 csr = DMA_CSR_DIR_TO_DEVICE | DMA_CSR_FLOW | DMA_CSR_IE_EOC
		| (I2S_DMA_REQUEST << DMA_CSR_REQ_SEL_SHIFT)
		| ((audio->bufferFrames * FRAME_SIZE - 4) & 0xfffc);
	write32(audio->channel, DMA_CSR, csr);
	write32(audio->channel, DMA_STATUS, read32(audio->channel, DMA_STATUS));
	write32(audio->channel, DMA_APB_SEQ,
		DMA_APB_SEQ_BUS_WIDTH_32 | DMA_APB_SEQ_WRAP_WORD_1);
	write32(audio->channel, DMA_APB_PTR, I2S1_BASE + I2S_FIFO1);
	write32(audio->channel, DMA_AHB_SEQ, DMA_AHB_SEQ_INTR_ENABLE
		| DMA_AHB_SEQ_BUS_WIDTH_32 | DMA_AHB_SEQ_BURST_4);
	write32(audio->channel, DMA_AHB_PTR, buffer_physical(audio, 0));
	write32(audio->channel, DMA_CSR, csr | DMA_CSR_ENABLE);
	// taken over once the first buffer is done (continuous mode)
	write32(audio->channel, DMA_AHB_PTR,
		buffer_physical(audio, 1 % audio->bufferCount));
	if (audio->spdifEnabled)
		start_spdif_dma(audio);

	// recording, from the I2S1 receive FIFO into the record buffers
	if (audio->recordInterruptInstalled) {
		audio->recording = 0;
		audio->framesRecorded = 0;
		audio->recordTime = system_time();
		audio->recordBuffersDone = 0;
		audio->recordBuffersReported = 0;
		while (acquire_sem_etc(audio->recordReadySem, 1, B_RELATIVE_TIMEOUT, 0)
				== B_OK) {
		}
		write32(audio->dma, APBDMA_IRQ_MASK_SET, 1U << RECORD_DMA_CHANNEL);
		volatile uint8* channel = audio->recordChannel;
		uint32 recordCsr = DMA_CSR_FLOW | DMA_CSR_IE_EOC
			| (I2S_DMA_REQUEST << DMA_CSR_REQ_SEL_SHIFT)
			| ((audio->bufferFrames * FRAME_SIZE - 4) & 0xfffc);
			// direction: from the device
		write32(channel, DMA_CSR, recordCsr);
		write32(channel, DMA_STATUS, read32(channel, DMA_STATUS));
		write32(channel, DMA_APB_SEQ,
			DMA_APB_SEQ_BUS_WIDTH_32 | DMA_APB_SEQ_WRAP_WORD_1);
		write32(channel, DMA_APB_PTR, I2S1_BASE + I2S_FIFO2);
		write32(channel, DMA_AHB_SEQ, DMA_AHB_SEQ_INTR_ENABLE
			| DMA_AHB_SEQ_BUS_WIDTH_32 | DMA_AHB_SEQ_BURST_4);
		write32(channel, DMA_AHB_PTR, record_physical(audio, 0));
		write32(channel, DMA_CSR, recordCsr | DMA_CSR_ENABLE);
		write32(channel, DMA_AHB_PTR,
			record_physical(audio, 1 % audio->bufferCount));
	}

	write32(audio->i2s, I2S_FIFO_SCR, I2S_FIFO_SCR_ATN_FOUR_SLOTS
		| I2S_FIFO_SCR_FIFO1_CLR | I2S_FIFO_SCR_FIFO2_CLR);
	if (audio->spdifEnabled) {
		// the DMA fills the S/PDIF FIFO first (TRM 27.3.3.7)
		spin(20);
		// TC_EN (channel status) made a television lose the picture
		write32(audio->spdif, SPDIF_CTRL,
			read32(audio->spdif, SPDIF_CTRL) | SPDIF_CTRL_TX_EN);
	}
	write32(audio->i2s, I2S_CTRL, read32(audio->i2s, I2S_CTRL)
		| I2S_CTRL_FIFO1_ENABLE
		| (audio->recordInterruptInstalled ? I2S_CTRL_FIFO2_ENABLE : 0));

	audio->running = true;
}


static void
stop_playback(tegra_audio* audio)
{
	if (!audio->running)
		return;

	write32(audio->i2s, I2S_CTRL, read32(audio->i2s, I2S_CTRL)
		& ~(I2S_CTRL_FIFO1_ENABLE | I2S_CTRL_FIFO2_ENABLE));
	if (audio->recordInterruptInstalled) {
		write32(audio->recordChannel, DMA_CSR,
			read32(audio->recordChannel, DMA_CSR)
				& ~(DMA_CSR_ENABLE | DMA_CSR_IE_EOC));
		write32(audio->recordChannel, DMA_STATUS,
			read32(audio->recordChannel, DMA_STATUS));
	}
	write32(audio->channel, DMA_CSR, read32(audio->channel, DMA_CSR)
		& ~(DMA_CSR_ENABLE | DMA_CSR_IE_EOC));
	write32(audio->channel, DMA_STATUS, read32(audio->channel, DMA_STATUS));
	if (audio->spdifEnabled) {
		write32(audio->spdif, SPDIF_CTRL, read32(audio->spdif, SPDIF_CTRL)
			& ~(SPDIF_CTRL_TC_EN | SPDIF_CTRL_TX_EN));
		write32(audio->spdifChannel, DMA_CSR,
			read32(audio->spdifChannel, DMA_CSR)
				& ~(DMA_CSR_ENABLE | DMA_CSR_IE_EOC));
		write32(audio->spdifChannel, DMA_STATUS,
			read32(audio->spdifChannel, DMA_STATUS));
	}
	audio->running = false;

	codec_sleep(audio);
}


static status_t
create_buffers(tegra_audio* audio, uint32 frames, uint32 count)
{
	if (audio->bufferArea >= B_OK) {
		if (audio->bufferFrames == frames && audio->bufferCount == count)
			return B_OK;
		delete_area(audio->bufferArea);
		audio->bufferArea = -1;
	}

	// playback buffers, then as many record buffers
	size_t size = ROUNDUP(frames * FRAME_SIZE * count * 2, B_PAGE_SIZE);
	void* address;
	audio->bufferArea = create_area("tegra audio buffers", &address,
		B_ANY_KERNEL_ADDRESS, size, B_32_BIT_CONTIGUOUS,
		B_READ_AREA | B_WRITE_AREA | B_KERNEL_READ_AREA
			| B_KERNEL_WRITE_AREA);
	if (audio->bufferArea < B_OK)
		return audio->bufferArea;

	physical_entry entry;
	status_t status = get_memory_map(address, size, &entry, 1);
	if (status == B_OK) {
		// the APB DMA does not snoop the caches
		status = vm_set_area_memory_type(audio->bufferArea, entry.address,
			B_UNCACHED_MEMORY);
	}
	if (status != B_OK) {
		delete_area(audio->bufferArea);
		audio->bufferArea = -1;
		return status;
	}

	audio->buffers = (uint8*)address;
	audio->buffersPhysical = entry.address;
	audio->bufferFrames = frames;
	audio->bufferCount = count;
	memset(audio->buffers, 0, size);
	return B_OK;
}


//	#pragma mark - multi_audio


static multi_channel_info sChannels[] = {
	{ 0, B_MULTI_OUTPUT_CHANNEL, B_CHANNEL_LEFT | B_CHANNEL_STEREO_BUS, 0 },
	{ 1, B_MULTI_OUTPUT_CHANNEL, B_CHANNEL_RIGHT | B_CHANNEL_STEREO_BUS, 0 },
	{ 2, B_MULTI_INPUT_CHANNEL, B_CHANNEL_LEFT | B_CHANNEL_STEREO_BUS, 0 },
	{ 3, B_MULTI_INPUT_CHANNEL, B_CHANNEL_RIGHT | B_CHANNEL_STEREO_BUS, 0 },
	{ 4, B_MULTI_OUTPUT_BUS, B_CHANNEL_LEFT | B_CHANNEL_STEREO_BUS,
		B_CHANNEL_MINI_JACK_STEREO },
	{ 5, B_MULTI_OUTPUT_BUS, B_CHANNEL_RIGHT | B_CHANNEL_STEREO_BUS,
		B_CHANNEL_MINI_JACK_STEREO },
	{ 6, B_MULTI_INPUT_BUS, B_CHANNEL_LEFT | B_CHANNEL_STEREO_BUS,
		B_CHANNEL_MINI_JACK_STEREO },
	{ 7, B_MULTI_INPUT_BUS, B_CHANNEL_RIGHT | B_CHANNEL_STEREO_BUS,
		B_CHANNEL_MINI_JACK_STEREO },
};


static status_t
get_description(tegra_audio* audio, multi_description* data)
{
	multi_description description;
	if (user_memcpy(&description, data, sizeof(description)) != B_OK)
		return B_BAD_ADDRESS;

	description.interface_version = B_CURRENT_INTERFACE_VERSION;
	description.interface_minimum = B_CURRENT_INTERFACE_VERSION;
	strlcpy(description.friendly_name, "Toshiba AC100 audio",
		sizeof(description.friendly_name));
	strlcpy(description.vendor_info, "NVIDIA Tegra 2, Realtek ALC5632",
		sizeof(description.vendor_info));

	description.output_channel_count = 2;
	description.input_channel_count = 2;
	description.output_bus_channel_count = 2;
	description.input_bus_channel_count = 2;
	description.aux_bus_channel_count = 0;
	description.output_rates = B_SR_44100;
	description.input_rates = B_SR_44100;
	description.max_cvsr_rate = 0;
	description.min_cvsr_rate = 0;
	description.output_formats = B_FMT_16BIT;
	description.input_formats = B_FMT_16BIT;
	description.lock_sources = B_MULTI_LOCK_INTERNAL;
	description.timecode_sources = 0;
	description.interface_flags = B_MULTI_INTERFACE_PLAYBACK
		| B_MULTI_INTERFACE_RECORD;
	description.start_latency = 30000;
	description.control_panel[0] = '\0';

	int32 requested = description.request_channel_count;
	if (user_memcpy(data, &description, sizeof(description)) != B_OK)
		return B_BAD_ADDRESS;
	// user_memcpy() takes kernel addresses, too
	if (requested >= (int32)B_COUNT_OF(sChannels)
		&& (!IS_USER_ADDRESS(description.channels)
			|| user_memcpy(description.channels, sChannels, sizeof(sChannels))
				!= B_OK)) {
		return B_BAD_ADDRESS;
	}
	return B_OK;
}


static status_t
get_enabled_channels(tegra_audio* audio, multi_channel_enable* data)
{
	multi_channel_enable enable;
	if (user_memcpy(&enable, data, sizeof(enable)) != B_OK)
		return B_BAD_ADDRESS;
	if (enable.enable_bits != NULL) {
		uchar bits = 0xf;
		if (!IS_USER_ADDRESS(enable.enable_bits)
			|| user_memcpy(enable.enable_bits, &bits, 1) != B_OK) {
			return B_BAD_ADDRESS;
		}
	}
	enable.lock_source = B_MULTI_LOCK_INTERNAL;
	return user_memcpy(data, &enable, sizeof(enable));
}


static status_t
get_global_format(tegra_audio* audio, multi_format_info* data)
{
	multi_format_info info;
	memset(&info, 0, sizeof(info));
	info.info_size = sizeof(info);
	info.output_latency = 0;
	info.input_latency = 0;
	info.timecode_kind = 0;
	info.output.rate = B_SR_44100;
	info.output.cvsr = SAMPLE_RATE;
	info.output.format = B_FMT_16BIT;
	info.input = info.output;
	return user_memcpy(data, &info, sizeof(info));
}


static status_t
set_global_format(tegra_audio* audio, multi_format_info* data)
{
	multi_format_info info;
	if (user_memcpy(&info, data, sizeof(info)) != B_OK)
		return B_BAD_ADDRESS;
	if ((info.output.rate != 0 && info.output.rate != B_SR_44100)
		|| (info.output.format != 0 && info.output.format != B_FMT_16BIT)) {
		return B_BAD_VALUE;
	}
	return B_OK;
}


enum {
	MIX_OUTPUT = 1,
	MIX_SPEAKER,
	MIX_SPEAKER_LEFT,
	MIX_SPEAKER_RIGHT,
	MIX_SPEAKER_MUTE,
	MIX_HEADPHONES,
	MIX_HEADPHONES_LEFT,
	MIX_HEADPHONES_RIGHT,
	MIX_HEADPHONES_MUTE,
	MIX_HDMI,
	MIX_HDMI_SOUND,
	MIX_HDMI_MUTES_SPEAKER,
	MIX_INPUT,
	MIX_RECORD,
	MIX_RECORD_LEFT,
	MIX_RECORD_RIGHT,
	MIX_SOURCE,
	MIX_SOURCE_BUILT_IN,
	MIX_SOURCE_HEADSET,
	MIX_BOOST,
	MIX_CONTROL_COUNT = MIX_BOOST
};

#define ALC5632_RECORD_BASE_DB	-16.5f
#define ALC5632_RECORD_MAX		31	// +30 dB
#define ALC5632_BOOST_STEP_DB	6.0f

#define ALC5632_STEP_DB			1.5f
#define ALC5632_MAX_LEVEL		31


static void
make_control(multi_mix_control& control, int32 id, uint32 flags,
	int32 parent, enum strind_id string, const char* name, int32 master = 0)
{
	memset(&control, 0, sizeof(control));
	control.id = id;
	control.flags = flags;
	control.parent = parent;
	control.string = string;
	control.master = master;
	strlcpy(control.name, name, sizeof(control.name));
	if ((flags & B_MULTI_MIX_GAIN) != 0) {
		control.gain.min_gain = -ALC5632_STEP_DB * ALC5632_MAX_LEVEL;
		control.gain.max_gain = 0;
		control.gain.granularity = ALC5632_STEP_DB;
	}
}


/*!	Output: the speaker and the headphones with their volume and mute, and
	HDMI: whether the sound goes there, and whether the speaker is off
	while a screen is plugged in.
*/
static status_t
list_mix_controls(tegra_audio* audio, multi_mix_control_info* data)
{
	multi_mix_control_info info;
	if (user_memcpy(&info, data, sizeof(info)) != B_OK)
		return B_BAD_ADDRESS;

	multi_mix_control controls[MIX_CONTROL_COUNT];
	int32 i = 0;
	make_control(controls[i++], MIX_OUTPUT, B_MULTI_MIX_GROUP, 0, S_OUTPUT,
		"");
	make_control(controls[i++], MIX_SPEAKER, B_MULTI_MIX_GROUP, MIX_OUTPUT,
		S_null, "Speaker");
	make_control(controls[i++], MIX_SPEAKER_LEFT, B_MULTI_MIX_GAIN,
		MIX_SPEAKER, S_null, "");
	make_control(controls[i++], MIX_SPEAKER_RIGHT, B_MULTI_MIX_GAIN,
		MIX_SPEAKER, S_null, "", MIX_SPEAKER_LEFT);
	make_control(controls[i++], MIX_SPEAKER_MUTE, B_MULTI_MIX_ENABLE,
		MIX_SPEAKER, S_MUTE, "");
	make_control(controls[i++], MIX_HEADPHONES, B_MULTI_MIX_GROUP,
		MIX_OUTPUT, S_HEADPHONE, "");
	make_control(controls[i++], MIX_HEADPHONES_LEFT, B_MULTI_MIX_GAIN,
		MIX_HEADPHONES, S_null, "");
	make_control(controls[i++], MIX_HEADPHONES_RIGHT, B_MULTI_MIX_GAIN,
		MIX_HEADPHONES, S_null, "", MIX_HEADPHONES_LEFT);
	make_control(controls[i++], MIX_HEADPHONES_MUTE, B_MULTI_MIX_ENABLE,
		MIX_HEADPHONES, S_MUTE, "");
	make_control(controls[i++], MIX_HDMI, B_MULTI_MIX_GROUP, MIX_OUTPUT,
		S_null, "HDMI");
	make_control(controls[i++], MIX_HDMI_SOUND, B_MULTI_MIX_ENABLE, MIX_HDMI,
		S_null, "Sound on the HDMI screen");
	make_control(controls[i++], MIX_HDMI_MUTES_SPEAKER, B_MULTI_MIX_ENABLE,
		MIX_HDMI, S_null, "Speaker off while a screen is plugged in");

	make_control(controls[i++], MIX_INPUT, B_MULTI_MIX_GROUP, 0, S_INPUT, "");
	make_control(controls[i++], MIX_RECORD, B_MULTI_MIX_GROUP, MIX_INPUT,
		S_null, "Recording");
	make_control(controls[i++], MIX_RECORD_LEFT, B_MULTI_MIX_GAIN,
		MIX_RECORD, S_null, "");
	make_control(controls[i++], MIX_RECORD_RIGHT, B_MULTI_MIX_GAIN,
		MIX_RECORD, S_null, "", MIX_RECORD_LEFT);
	for (int32 c = i - 2; c < i; c++) {
		controls[c].gain.min_gain = ALC5632_RECORD_BASE_DB;
		controls[c].gain.max_gain = ALC5632_RECORD_BASE_DB
			+ ALC5632_STEP_DB * ALC5632_RECORD_MAX;
	}
	make_control(controls[i++], MIX_SOURCE, B_MULTI_MIX_MUX, MIX_RECORD,
		S_null, "Microphone");
	make_control(controls[i++], MIX_SOURCE_BUILT_IN, B_MULTI_MIX_MUX_VALUE,
		MIX_SOURCE, S_null, "Built-in");
	make_control(controls[i++], MIX_SOURCE_HEADSET, B_MULTI_MIX_MUX_VALUE,
		MIX_SOURCE, S_null, "Headset");
	make_control(controls[i++], MIX_BOOST, B_MULTI_MIX_GROUP, MIX_INPUT,
		S_null, "Boost");
	controls[i - 1].flags = B_MULTI_MIX_GAIN;
	controls[i - 1].parent = MIX_RECORD;
	controls[i - 1].gain.min_gain = 0;
	controls[i - 1].gain.max_gain = ALC5632_BOOST_STEP_DB * 7;
	controls[i - 1].gain.granularity = ALC5632_BOOST_STEP_DB;

	int32 count = min_c(info.control_count, (int32)B_COUNT_OF(controls));
	if (count < 0 || (count > 0 && !IS_USER_ADDRESS(info.controls))
		|| user_memcpy(info.controls, controls,
			count * sizeof(multi_mix_control)) != B_OK) {
		return B_BAD_ADDRESS;
	}
	info.control_count = B_COUNT_OF(controls);
	return user_memcpy(data, &info, sizeof(info));
}


static status_t
mix_values(tegra_audio* audio, multi_mix_value_info* data, bool set)
{
	multi_mix_value_info info;
	if (user_memcpy(&info, data, sizeof(info)) != B_OK
		|| info.item_count < 0 || info.item_count > 64
		|| (info.item_count > 0 && !IS_USER_ADDRESS(info.values))) {
		return B_BAD_ADDRESS;
	}

	MutexLocker locker(audio->lock);
	bool changedInput = false;
	for (int32 i = 0; i < info.item_count; i++) {
		multi_mix_value value;
		if (user_memcpy(&value, &info.values[i], sizeof(value)) != B_OK)
			return B_BAD_ADDRESS;

		uint8* level = NULL;
		bool* flag = NULL;
		bool input = false;
		switch (value.id) {
			case MIX_RECORD_LEFT:
			case MIX_RECORD_RIGHT:
			{
				uint8& record = audio->recordLevel[value.id - MIX_RECORD_LEFT];
				if (set) {
					int32 steps = (int32)((value.gain - ALC5632_RECORD_BASE_DB)
						/ ALC5632_STEP_DB + 0.5f);
					record = max_c(0, min_c(steps, ALC5632_RECORD_MAX));
				} else {
					value.gain = ALC5632_RECORD_BASE_DB
						+ ALC5632_STEP_DB * record;
				}
				input = true;
				break;
			}
			case MIX_SOURCE:
				if (set)
					audio->inputSource = value.mux == 1 ? 1 : 0;
				else
					value.mux = audio->inputSource;
				input = true;
				break;
			case MIX_BOOST:
				if (set) {
					int32 steps = (int32)(value.gain / ALC5632_BOOST_STEP_DB
						+ 0.5f);
					audio->micBoost = max_c(0, min_c(steps, 7));
				} else
					value.gain = ALC5632_BOOST_STEP_DB * audio->micBoost;
				input = true;
				break;
		}
		if (input) {
			if (set)
				changedInput = true;
			else if (user_memcpy(&info.values[i], &value, sizeof(value))
					!= B_OK) {
				return B_BAD_ADDRESS;
			}
			continue;
		}
		switch (value.id) {
			case MIX_SPEAKER_LEFT:
			case MIX_SPEAKER_RIGHT:
				level = &audio->speakerLevel[value.id - MIX_SPEAKER_LEFT];
				break;
			case MIX_HEADPHONES_LEFT:
			case MIX_HEADPHONES_RIGHT:
				level = &audio->headphoneLevel[value.id - MIX_HEADPHONES_LEFT];
				break;
			case MIX_SPEAKER_MUTE:
				flag = &audio->speakerMuted;
				break;
			case MIX_HEADPHONES_MUTE:
				flag = &audio->headphonesMuted;
				break;
			case MIX_HDMI_SOUND:
				flag = &audio->spdifEnabled;
				break;
			case MIX_HDMI_MUTES_SPEAKER:
				flag = &audio->hdmiMutesSpeaker;
				break;
			default:
				continue;
		}

		if (!set) {
			if (level != NULL)
				value.gain = -ALC5632_STEP_DB * *level;
			else
				value.enable = *flag;
			if (user_memcpy(&info.values[i], &value, sizeof(value)) != B_OK)
				return B_BAD_ADDRESS;
			continue;
		}

		if (level != NULL) {
			int32 steps = (int32)(-value.gain / ALC5632_STEP_DB + 0.5f);
			*level = max_c(0, min_c(steps, ALC5632_MAX_LEVEL));
		} else if (flag == &audio->spdifEnabled) {
			// only with the S/PDIF controller set up at start
			bool enable = value.enable && audio->spdifInterruptInstalled;
			if (enable != audio->spdifEnabled) {
				// both DMA channels start together with the next buffer
				stop_playback(audio);
				audio->spdifEnabled = enable;

			}
		} else
			*flag = value.enable;
	}

	if (set)
		set_outputs(audio);
	if (changedInput)
		set_input(audio);
	return B_OK;
}


static status_t
get_buffers(tegra_audio* audio, multi_buffer_list* data)
{
	multi_buffer_list list;
	if (user_memcpy(&list, data, sizeof(list)) != B_OK)
		return B_BAD_ADDRESS;
	if (list.request_playback_buffers < BUFFER_COUNT
		|| list.request_playback_channels < 2) {
		return B_BAD_VALUE;
	}

	uint32 frames = list.request_playback_buffer_size;
	if (frames == 0 || frames > MAX_BUFFER_FRAMES)
		frames = DEFAULT_BUFFER_FRAMES;
	frames = ROUNDUP(frames, 4);
		// the DMA moves bursts of 4 words

	MutexLocker locker(audio->lock);
	stop_playback(audio);
	status_t status = create_buffers(audio, frames, BUFFER_COUNT);
	if (status != B_OK)
		return status;

	bool record = audio->recordInterruptInstalled
		&& list.request_record_buffers >= BUFFER_COUNT
		&& list.request_record_channels >= 2;
	list.flags = B_MULTI_BUFFER_PLAYBACK | (record ? B_MULTI_BUFFER_RECORD : 0);
	list.return_playback_buffers = BUFFER_COUNT;
	list.return_playback_channels = 2;
	list.return_playback_buffer_size = frames;
	list.return_record_buffers = record ? BUFFER_COUNT : 0;
	list.return_record_channels = record ? 2 : 0;
	list.return_record_buffer_size = record ? frames : 0;

	// the record buffers follow the playback ones
	for (int32 i = 0; i < BUFFER_COUNT * (record ? 2 : 1); i++) {
		buffer_desc descs[2];
		for (int32 channel = 0; channel < 2; channel++) {
			descs[channel].base = (char*)audio->buffers
				+ i * frames * FRAME_SIZE + channel * 2;
			descs[channel].stride = FRAME_SIZE;
		}
		buffer_desc** buffers = i < BUFFER_COUNT
			? list.playback_buffers : list.record_buffers;
		buffer_desc* userDescs;
		if (!IS_USER_ADDRESS(buffers)
			|| user_memcpy(&userDescs, &buffers[i % BUFFER_COUNT],
				sizeof(userDescs)) != B_OK
			|| !IS_USER_ADDRESS(userDescs)
			|| user_memcpy(userDescs, descs, sizeof(descs)) != B_OK) {
			return B_BAD_ADDRESS;
		}
	}

	TRACE_ALWAYS("%d buffers of %" B_PRIu32 " frames\n", BUFFER_COUNT,
		frames);
	return user_memcpy(data, &list, sizeof(list));
}


static status_t
buffer_exchange(tegra_audio* audio, multi_buffer_info* data)
{
	multi_buffer_info info;
	if (user_memcpy(&info, data, sizeof(info)) != B_OK)
		return B_BAD_ADDRESS;

	{
		MutexLocker locker(audio->lock);
		if (audio->bufferArea < B_OK)
			return B_ERROR;
		start_playback(audio);
	}

	status_t status = acquire_sem_etc(audio->bufferReadySem, 1,
		B_CAN_INTERRUPT | B_RELATIVE_TIMEOUT, 500000);
	if (status == B_TIMED_OUT) {
		static int32 sReported = 0;
		if (atomic_add(&sReported, 1) < 5) {
			TRACE_ALWAYS("no DMA interrupt: DMA status %#" B_PRIx32
				", I2S status %#" B_PRIx32 "\n",
				read32(audio->channel, DMA_STATUS),
				read32(audio->i2s, I2S_STATUS));
		}
	} else if (status != B_OK)
		return status;

	cpu_status state = disable_interrupts();
	acquire_spinlock(&audio->interruptLock);
	info.playback_buffer_cycle = audio->playing;
	info.played_real_time = audio->realTime;
	info.played_frames_count = audio->framesPlayed;
	release_spinlock(&audio->interruptLock);
	restore_interrupts(state);

	if (audio->recordInterruptInstalled) {
		// The exchange follows the playback DMA, and the record DMA, which
		// started with it on the same clock, finishes its buffers at almost
		// the same moment. Reading where it is right now handed out the
		// buffer of the previous exchange again whenever its interrupt came
		// a little later, or skipped one when two had come; multi_audio
		// drops a buffer it already had, so a third of the recording was
		// lost, a few milliseconds every buffer, and voices sounded
		// metallic. Wait for the record buffer after the one handed out
		// last, at most for one buffer.
		bigtime_t bufferTime = (bigtime_t)audio->bufferFrames * 1000000
			/ SAMPLE_RATE;
		while (status == B_OK) {
			state = disable_interrupts();
			acquire_spinlock(&audio->interruptLock);
			bool ready = audio->recordBuffersDone
				> audio->recordBuffersReported;
			release_spinlock(&audio->interruptLock);
			restore_interrupts(state);
			if (ready)
				break;
			if (acquire_sem_etc(audio->recordReadySem, 1,
					B_CAN_INTERRUPT | B_RELATIVE_TIMEOUT, bufferTime) != B_OK)
				break;
		}

		state = disable_interrupts();
		acquire_spinlock(&audio->interruptLock);
		// the buffer the DMA just filled
		info.record_buffer_cycle = (audio->recording + audio->bufferCount - 1)
			% audio->bufferCount;
		info.recorded_real_time = audio->recordTime;
		info.recorded_frames_count = audio->framesRecorded;
		audio->recordBuffersReported = audio->recordBuffersDone;
		release_spinlock(&audio->interruptLock);
		restore_interrupts(state);
		info.flags = B_MULTI_BUFFER_PLAYBACK | B_MULTI_BUFFER_RECORD;
	} else {
		info.record_buffer_cycle = 0;
		info.recorded_real_time = 0;
		info.recorded_frames_count = 0;
		info.flags = B_MULTI_BUFFER_PLAYBACK;
	}

	return user_memcpy(data, &info, sizeof(info));
}


static status_t
buffer_force_stop(tegra_audio* audio)
{
	MutexLocker locker(audio->lock);
	stop_playback(audio);
	return B_OK;
}


//	#pragma mark - device module


static status_t
tegra_audio_init_device(void* driverCookie, void** _deviceCookie)
{
	*_deviceCookie = driverCookie;
	return B_OK;
}


static void
tegra_audio_uninit_device(void* deviceCookie)
{
}


static status_t
tegra_audio_open(void* deviceCookie, const char* path, int openMode,
	void** _cookie)
{
	tegra_audio* audio = (tegra_audio*)deviceCookie;
	tegra_audio_cookie* cookie = new(std::nothrow) tegra_audio_cookie;
	if (cookie == NULL)
		return B_NO_MEMORY;
	cookie->audio = audio;

	MutexLocker locker(audio->lock);
	if (audio->opened) {
		delete cookie;
		return B_BUSY;
	}
	audio->opened = true;
	*_cookie = cookie;
	return B_OK;
}


static status_t
tegra_audio_close(void* cookie)
{
	return B_OK;
}


static status_t
tegra_audio_free(void* _cookie)
{
	tegra_audio_cookie* cookie = (tegra_audio_cookie*)_cookie;
	tegra_audio* audio = cookie->audio;
	{
		MutexLocker locker(audio->lock);
		stop_playback(audio);
		audio->opened = false;
	}
	delete cookie;
	return B_OK;
}


static status_t
tegra_audio_read(void* cookie, off_t position, void* buffer, size_t* _length)
{
	*_length = 0;
	return B_NOT_ALLOWED;
}


static status_t
tegra_audio_write(void* cookie, off_t position, const void* buffer,
	size_t* _length)
{
	*_length = 0;
	return B_NOT_ALLOWED;
}


static status_t
tegra_audio_control(void* _cookie, uint32 op, void* arg, size_t length)
{
	tegra_audio_cookie* cookie = (tegra_audio_cookie*)_cookie;
	tegra_audio* audio = cookie->audio;

	switch (op) {
		case B_MULTI_GET_DESCRIPTION:
			return get_description(audio, (multi_description*)arg);
		case B_MULTI_GET_ENABLED_CHANNELS:
			return get_enabled_channels(audio, (multi_channel_enable*)arg);
		case B_MULTI_SET_ENABLED_CHANNELS:
			return B_OK;
		case B_MULTI_GET_GLOBAL_FORMAT:
			return get_global_format(audio, (multi_format_info*)arg);
		case B_MULTI_SET_GLOBAL_FORMAT:
			return set_global_format(audio, (multi_format_info*)arg);
		case B_MULTI_LIST_MIX_CONTROLS:
			return list_mix_controls(audio, (multi_mix_control_info*)arg);
		case B_MULTI_GET_MIX:
			return mix_values(audio, (multi_mix_value_info*)arg, false);
		case B_MULTI_SET_MIX:
			return mix_values(audio, (multi_mix_value_info*)arg, true);
		case B_MULTI_GET_BUFFERS:
			return get_buffers(audio, (multi_buffer_list*)arg);
		case B_MULTI_BUFFER_EXCHANGE:
			return buffer_exchange(audio, (multi_buffer_info*)arg);
		case B_MULTI_BUFFER_FORCE_STOP:
			return buffer_force_stop(audio);
	}

	return B_BAD_VALUE;
}


//	#pragma mark - driver module


static float
tegra_audio_supports_device(device_node* parent)
{
	const char* bus;
	const char* hid;
	if (sDeviceManager->get_attr_string(parent, B_DEVICE_BUS, &bus, false)
			!= B_OK || strcmp(bus, "i2c") != 0
		|| sDeviceManager->get_attr_string(parent, ACPI_DEVICE_HID_ITEM, &hid,
			false) != B_OK || strcmp(hid, "realtek,alc5632") != 0) {
		return 0.0f;
	}
	return 0.8f;
}


static status_t
tegra_audio_register_device(device_node* parent)
{
	device_attr attrs[] = {
		{ B_DEVICE_PRETTY_NAME, B_STRING_TYPE,
			{ .string = "Toshiba AC100 audio" }},
		{}
	};

	return sDeviceManager->register_node(parent,
		TEGRA_AUDIO_DRIVER_MODULE_NAME, attrs, NULL, NULL);
}


static void
stop_jack_thread(tegra_audio* audio)
{
	if (audio->jackThread < B_OK)
		return;
	audio->quitJackThread = true;
	if (audio->jackSem >= B_OK)
		release_sem(audio->jackSem);
	wait_for_thread(audio->jackThread, NULL);
	audio->jackThread = -1;
}


static void
tegra_audio_free_resources(tegra_audio* audio)
{
	stop_jack_thread(audio);
	stop_jack_interrupts(audio);
	if (audio->jackSem >= B_OK)
		delete_sem(audio->jackSem);
	if (audio->gpioArea >= B_OK)
		delete_area(audio->gpioArea);
	if (audio->interruptInstalled) {
		remove_io_interrupt_handler(APBDMA_CHANNEL_IRQ, dma_interrupt,
			audio);
	}
	if (audio->spdifInterruptInstalled) {
		remove_io_interrupt_handler(SPDIF_DMA_CHANNEL_IRQ,
			spdif_dma_interrupt, audio);
	}
	if (audio->recordInterruptInstalled) {
		remove_io_interrupt_handler(RECORD_DMA_CHANNEL_IRQ,
			record_dma_interrupt, audio);
	}
	if (audio->clocksEnabled) {
		// the DMA controller's clock and PLL A are not only ours
		set_clock(audio, CLOCK_SPDIF, false);
		set_clock(audio, CLOCK_CDEV1, false);
		set_clock(audio, CLOCK_I2S1, false);
	}
	if (audio->bufferArea >= B_OK)
		delete_area(audio->bufferArea);
	if (audio->bufferReadySem >= B_OK)
		delete_sem(audio->bufferReadySem);
	if (audio->recordReadySem >= B_OK)
		delete_sem(audio->recordReadySem);
	if (audio->dmaArea >= B_OK)
		delete_area(audio->dmaArea);
	if (audio->i2sArea >= B_OK)
		delete_area(audio->i2sArea);
	if (audio->miscArea >= B_OK)
		delete_area(audio->miscArea);
	if (audio->carArea >= B_OK)
		delete_area(audio->carArea);
	mutex_destroy(&audio->lock);
	delete audio;
}


static status_t
tegra_audio_init_driver(device_node* node, void** _cookie)
{
	tegra_audio* audio = new(std::nothrow) tegra_audio;
	if (audio == NULL)
		return B_NO_MEMORY;
	memset((void*)audio, 0, sizeof(*audio));
	audio->node = node;
	audio->carArea = audio->miscArea = audio->i2sArea = audio->dmaArea = -1;
	audio->bufferArea = -1;
	audio->gpioArea = -1;
	audio->jackThread = -1;
	audio->jackSem = -1;
	audio->gpio = NULL;
	audio->jackInterrupts = false;
	audio->bufferReadySem = -1;
	audio->recordReadySem = -1;
	mutex_init(&audio->lock, "tegra audio");
	B_INITIALIZE_SPINLOCK(&audio->interruptLock);

	device_node* parent = sDeviceManager->get_parent_node(node);
	status_t status = sDeviceManager->get_driver(parent,
		(driver_module_info**)&audio->i2c, (void**)&audio->i2cCookie);
	sDeviceManager->put_node(parent);
	if (status != B_OK) {
		tegra_audio_free_resources(audio);
		return status;
	}

	audio->carArea = map_registers("tegra car", CAR_BASE, &audio->car);
	audio->miscArea = map_registers("tegra apb misc", APB_MISC_BASE,
		&audio->misc);
	audio->i2sArea = map_registers("tegra i2s1", I2S1_BASE & ~(B_PAGE_SIZE - 1),
		&audio->i2s);
	// the DMA controller's second page holds the channels
	void* dmaBase;
	audio->dmaArea = map_physical_memory("tegra apb dma", APBDMA_BASE,
		2 * B_PAGE_SIZE, B_ANY_KERNEL_ADDRESS,
		B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA, &dmaBase);
	if (audio->carArea < B_OK || audio->miscArea < B_OK
		|| audio->i2sArea < B_OK || audio->dmaArea < B_OK) {
		tegra_audio_free_resources(audio);
		return B_NO_MEMORY;
	}
	audio->dma = (volatile uint8*)dmaBase;
	audio->channel = audio->dma + APBDMA_CHANNEL_OFFSET;
	audio->spdifChannel = audio->dma + SPDIF_DMA_CHANNEL_OFFSET;
	audio->recordChannel = audio->dma + RECORD_DMA_CHANNEL_OFFSET;
	audio->spdif = audio->i2s + (SPDIF_BASE & (B_PAGE_SIZE - 1));
	audio->i2s += I2S1_BASE & (B_PAGE_SIZE - 1);

	audio->bufferReadySem = create_sem(0, "tegra audio buffer ready");
	audio->recordReadySem = create_sem(0, "tegra audio record ready");
	if (audio->bufferReadySem < B_OK || audio->recordReadySem < B_OK) {
		tegra_audio_free_resources(audio);
		return B_NO_MEMORY;
	}

	status = setup_clocks(audio);
	if (status == B_OK) {
		setup_pins_and_das(audio);
		setup_i2s(audio);
		status = codec_init(audio);
	}
	if (status == B_OK) {
		status = install_io_interrupt_handler(APBDMA_CHANNEL_IRQ,
			dma_interrupt, audio, 0);
		audio->interruptInstalled = status == B_OK;
	}
	TRACE_ALWAYS("init: %s\n", strerror(status));
	if (status != B_OK) {
		tegra_audio_free_resources(audio);
		return status;
	}

	// "spdif false" in the tegra_audio driver settings keeps the sound off
	// the S/PDIF controller and HDMI
	void* settings = load_driver_settings("tegra_audio");
	bool spdif = get_driver_boolean_parameter(settings, "spdif", true, true);
	// "hdmi_mutes_speaker false" keeps the speaker on with an HDMI screen
	audio->hdmiMutesSpeaker = get_driver_boolean_parameter(settings,
		"hdmi_mutes_speaker", true, true);
	unload_driver_settings(settings);

	// The S/PDIF controller is always set up, so that the mixer control
	// can turn the HDMI sound on and off
	setup_spdif(audio);
	audio->spdifInterruptInstalled = install_io_interrupt_handler(
		SPDIF_DMA_CHANNEL_IRQ, spdif_dma_interrupt, audio, 0) == B_OK;
	audio->spdifEnabled = spdif && audio->spdifInterruptInstalled;
	TRACE_ALWAYS("S/PDIF: %s\n", audio->spdifEnabled ? "on" : "off");

	// recording: the built-in microphone, 0 dB, no boost
	audio->recordLevel[0] = audio->recordLevel[1] = 11;
	// The built-in digital microphone only follows the boost (the record
	// gain is that of the analog path): +24 dB gives speech a good level,
	// with the room noise around -33 dBFS
	audio->micBoost = 4;
	audio->inputSource = 0;
	audio->recordInterruptInstalled = install_io_interrupt_handler(
		RECORD_DMA_CHANNEL_IRQ, record_dma_interrupt, audio, 0) == B_OK;
	if (audio->recordInterruptInstalled) {
		MutexLocker locker(audio->lock);
		set_input(audio);
	}

	// the volumes codec_init() set
	uint16 volume;
	if (codec_read(audio, ALC5632_SPK_OUT_VOL, &volume) == B_OK) {
		audio->speakerLevel[0] = (volume >> 8) & 0x1f;
		audio->speakerLevel[1] = volume & 0x1f;
	}
	if (codec_read(audio, ALC5632_HP_OUT_VOL, &volume) == B_OK) {
		audio->headphoneLevel[0] = (volume >> 8) & 0x1f;
		audio->headphoneLevel[1] = volume & 0x1f;
	}
	start_jack_detection(audio);

	{
		// until something plays
		MutexLocker locker(audio->lock);
		if (!audio->running)
			codec_sleep(audio);
	}

	*_cookie = audio;
	return B_OK;
}


static void
tegra_audio_uninit_driver(void* cookie)
{
	tegra_audio* audio = (tegra_audio*)cookie;
	stop_jack_thread(audio);
	{
		MutexLocker locker(audio->lock);
		stop_playback(audio);
	}
	tegra_audio_free_resources(audio);
}


static status_t
tegra_audio_register_child_devices(void* cookie)
{
	tegra_audio* audio = (tegra_audio*)cookie;
	return sDeviceManager->publish_device(audio->node,
		"audio/hmulti/tegra_audio/1", TEGRA_AUDIO_DEVICE_MODULE_NAME);
}


static driver_module_info sTegraAudioDriver = {
	{
		TEGRA_AUDIO_DRIVER_MODULE_NAME,
		0,
		NULL
	},

	tegra_audio_supports_device,
	tegra_audio_register_device,
	tegra_audio_init_driver,
	tegra_audio_uninit_driver,
	tegra_audio_register_child_devices,
	NULL,	// rescan
	NULL,	// device_removed
};


static device_module_info sTegraAudioDevice = {
	{
		TEGRA_AUDIO_DEVICE_MODULE_NAME,
		0,
		NULL
	},

	tegra_audio_init_device,
	tegra_audio_uninit_device,
	NULL,	// device_removed

	tegra_audio_open,
	tegra_audio_close,
	tegra_audio_free,
	tegra_audio_read,
	tegra_audio_write,
	NULL,	// io
	tegra_audio_control,

	NULL,	// select
	NULL,	// deselect
};


module_dependency module_dependencies[] = {
	{ B_DEVICE_MANAGER_MODULE_NAME, (module_info**)&sDeviceManager },
	{}
};


module_info* modules[] = {
	(module_info*)&sTegraAudioDriver,
	(module_info*)&sTegraAudioDevice,
	NULL
};
