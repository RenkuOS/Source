/* SPDX-License-Identifier: GPL-2.0 */
#ifndef LINUX_SSBN_H_
#define LINUX_SSBN_H_

#include <linux/bits.h>
#include <linux/device.h>
#include <linux/list.h>
#include <linux/types.h>
#include <linux/spinlock.h>
#include <linux/pci.h>
#include <linux/gpio/driver.h>
#include <linux/mod_devicetable.h>
#include <linux/dma-mapping.h>
#include <linux/platform_device.h>

#include <ssb-next/ssbn_regs.h>


struct pcmcia_device;
struct ssbn_bus;
struct ssbn_driver;

/* As struct ssb_device_id in <linux/mod_devicetable.h> */
struct ssbn_device_id {
	__u16	vendor;
	__u16	coreid;
	__u8	revision;
	__u8	__pad;
} __packed __aligned(2);
#define SSBN_DEVICE(_vendor, _coreid, _revision)  \
	{ .vendor = _vendor, .coreid = _coreid, .revision = _revision, }

#define SSBN_ANY_VENDOR		0xFFFF
#define SSBN_ANY_ID		0xFFFF
#define SSBN_ANY_REV		0xFF

struct ssbn_sprom_core_pwr_info {
	u8 itssi_2g, itssi_5g;
	u8 maxpwr_2g, maxpwr_5gl, maxpwr_5g, maxpwr_5gh;
	u16 pa_2g[4], pa_5gl[4], pa_5g[4], pa_5gh[4];

	/* SROM rev 11 */
	u8 maxp2ga;
	u8 maxp5ga[4];
	u16 pa2ga[3];
	u16 pa5ga[12];
};

/* Per-band rx gain context, one value per RF chain. SROM rev 11. */
struct ssbn_sprom_rxgains {
	u8 elnagain[3];
	u8 triso[3];
	u8 trelnabyp[3];
};

struct ssbn_sprom {
	u8 revision;
	u8 il0mac[6] __aligned(sizeof(u16));	/* MAC address for 802.11b/g */
	u8 et0mac[6] __aligned(sizeof(u16));	/* MAC address for Ethernet */
	u8 et1mac[6] __aligned(sizeof(u16));	/* MAC address for 802.11a */
	u8 et2mac[6] __aligned(sizeof(u16));	/* MAC address for extra Ethernet */
	u8 et0phyaddr;		/* MII address for enet0 */
	u8 et1phyaddr;		/* MII address for enet1 */
	u8 et2phyaddr;		/* MII address for enet2 */
	u8 et0mdcport;		/* MDIO for enet0 */
	u8 et1mdcport;		/* MDIO for enet1 */
	u8 et2mdcport;		/* MDIO for enet2 */
	u16 dev_id;		/* Device ID overriding e.g. PCI ID */
	u16 board_rev;		/* Board revision number from SPROM. */
	u16 board_num;		/* Board number from SPROM. */
	u16 board_type;		/* Board type from SPROM. */
	u8 country_code;	/* Country Code */
	char alpha2[2];		/* Country Code as two chars like EU or US */
	u8 leddc_on_time;	/* LED Powersave Duty Cycle On Count */
	u8 leddc_off_time;	/* LED Powersave Duty Cycle Off Count */
	u8 ant_available_a;	/* 2GHz antenna available bits (up to 4) */
	u8 ant_available_bg;	/* 5GHz antenna available bits (up to 4) */
	u16 pa0b0;
	u16 pa0b1;
	u16 pa0b2;
	u16 pa1b0;
	u16 pa1b1;
	u16 pa1b2;
	u16 pa1lob0;
	u16 pa1lob1;
	u16 pa1lob2;
	u16 pa1hib0;
	u16 pa1hib1;
	u16 pa1hib2;
	u8 gpio0;		/* GPIO pin 0 */
	u8 gpio1;		/* GPIO pin 1 */
	u8 gpio2;		/* GPIO pin 2 */
	u8 gpio3;		/* GPIO pin 3 */
	u8 gpio_ext[12];	/* GPIO pins 4-15; NVRAM ledbh4-ledbh15 only,
				 * no SPROM revision carries them */
	u8 avvmid[3][5][2];	/* NVRAM AvVmid_c0..2: {Av, Vmid} for 2g, 5gl,
				 * 5gml, 5gmu, 5gh */
	u8 avvmid_valid;	/* bit per chain whose AvVmid_cN parsed */
	u8 maxpwr_bg;		/* 2.4GHz Amplifier Max Power (in dBm Q5.2) */
	u8 maxpwr_al;		/* 5.2GHz Amplifier Max Power (in dBm Q5.2) */
	u8 maxpwr_a;		/* 5.3GHz Amplifier Max Power (in dBm Q5.2) */
	u8 maxpwr_ah;		/* 5.8GHz Amplifier Max Power (in dBm Q5.2) */
	u8 itssi_a;		/* Idle TSSI Target for A-PHY */
	u8 itssi_bg;		/* Idle TSSI Target for B/G-PHY */
	u8 tri2g;		/* 2.4GHz TX isolation */
	u8 tri5gl;		/* 5.2GHz TX isolation */
	u8 tri5g;		/* 5.3GHz TX isolation */
	u8 tri5gh;		/* 5.8GHz TX isolation */
	u8 txpid2g[4];		/* 2GHz TX power index */
	u8 txpid5gl[4];		/* 4.9 - 5.1GHz TX power index */
	u8 txpid5g[4];		/* 5.1 - 5.5GHz TX power index */
	u8 txpid5gh[4];		/* 5.5 - ...GHz TX power index */
	s8 rxpo2g;		/* 2GHz RX power offset */
	s8 rxpo5g;		/* 5GHz RX power offset */
	u8 rssisav2g;		/* 2GHz RSSI params */
	u8 rssismc2g;
	u8 rssismf2g;
	u8 bxa2g;		/* 2GHz BX arch */
	u8 rssisav5g;		/* 5GHz RSSI params */
	u8 rssismc5g;
	u8 rssismf5g;
	u8 bxa5g;		/* 5GHz BX arch */
	u16 cck2gpo;		/* CCK power offset */
	u32 ofdm2gpo;		/* 2.4GHz OFDM power offset */
	u32 ofdm5glpo;		/* 5.2GHz OFDM power offset */
	u32 ofdm5gpo;		/* 5.3GHz OFDM power offset */
	u32 ofdm5ghpo;		/* 5.8GHz OFDM power offset */
	u32 boardflags;
	u32 boardflags2;
	u32 boardflags3;
	/* TODO: Switch all drivers to new u32 fields and drop below ones */
	u16 boardflags_lo;	/* Board flags (bits 0-15) */
	u16 boardflags_hi;	/* Board flags (bits 16-31) */
	u16 boardflags2_lo;	/* Board flags (bits 32-47) */
	u16 boardflags2_hi;	/* Board flags (bits 48-63) */

	struct ssbn_sprom_core_pwr_info core_pwr_info[4];

	/* Antenna gain values for up to 4 antennas
	 * on each band. Values in dBm/4 (Q5.2). Negative gain means the
	 * loss in the connectors is bigger than the gain. */
	struct {
		s8 a0, a1, a2, a3;
	} antenna_gain;

	struct {
		struct {
			u8 tssipos, extpa_gain, pdet_range, tr_iso, antswlut;
		} ghz2;
		struct {
			u8 tssipos, extpa_gain, pdet_range, tr_iso, antswlut;
		} ghz5;
	} fem;

	u16 mcs2gpo[8];
	u16 mcs5gpo[8];
	u16 mcs5glpo[8];
	u16 mcs5ghpo[8];
	u8 opo;

	s8 rxgainerr2ga[3];
	s8 rxgainerr5gla[3];
	s8 rxgainerr5gma[3];
	s8 rxgainerr5gha[3];
	s8 rxgainerr5gua[3];

	u8 noiselvl2ga[3];
	u8 noiselvl5gla[3];
	u8 noiselvl5gma[3];
	u8 noiselvl5gha[3];
	u8 noiselvl5gua[3];

	u8 regrev;
	u8 txchain;
	u8 rxchain;
	u8 antswitch;
	u16 cddpo;
	u16 stbcpo;
	u16 bw40po;
	u16 bwduppo;

	u8 tempthresh;
	u8 tempoffset;
	u16 rawtempsense;
	u8 measpower;
	u8 tempsense_slope;
	u8 tempcorrx;
	u8 tempsense_option;
	u8 freqoffset_corr;
	u8 iqcal_swp_dis;
	u8 hw_iqcal_en;
	s8 elna2g;
	s8 elna5g;
	u8 phycal_tempdelta;
	u8 temps_period;
	u8 temps_hysteresis;
	u8 measpower1;
	u8 measpower2;
	u8 pcieingress_war;

	/* power per rate from sromrev 9 */
	u16 cckbw202gpo;
	u16 cckbw20ul2gpo;
	u32 legofdmbw202gpo;
	u32 legofdmbw20ul2gpo;
	u32 legofdmbw205glpo;
	u32 legofdmbw20ul5glpo;
	u32 legofdmbw205gmpo;
	u32 legofdmbw20ul5gmpo;
	u32 legofdmbw205ghpo;
	u32 legofdmbw20ul5ghpo;
	u32 mcsbw202gpo;
	u32 mcsbw20ul2gpo;
	u32 mcsbw402gpo;
	u32 mcsbw205glpo;
	u32 mcsbw20ul5glpo;
	u32 mcsbw405glpo;
	u32 mcsbw205gmpo;
	u32 mcsbw20ul5gmpo;
	u32 mcsbw405gmpo;
	u32 mcsbw205ghpo;
	u32 mcsbw20ul5ghpo;
	u32 mcsbw405ghpo;
	u16 mcs32po;
	u16 legofdm40duppo;
	u8 sar2g;
	u8 sar5g;

	/* from sromrev 10 */
	u16 cckpwroffset;
	u32 swctrlmap_2g[5];

	/* SROM rev 11. Populated by the rev 11 extractor from the device's
	 * SPROM, or by bcm47xx_sprom from NVRAM on a board without one; zero
	 * on rev <= 10 boards.
	 */
	struct ssbn_sprom_rxgains rxgains_2g;
	struct ssbn_sprom_rxgains rxgains_5gl;
	struct ssbn_sprom_rxgains rxgains_5gm;
	struct ssbn_sprom_rxgains rxgains_5gh;
	u8 subband5gver;
	/* Antenna gain in quarter dB, per band: agbg0 for 2.4 GHz, aga0 for
	 * 5 GHz, decoded by ssbn_sprom_antgain_qdb(). */
	s8 antenna_gain_qdb[2];
	u16 dot11agofdmhrbw202gpo;
	u16 ofdmlrbw202gpo;
	u32 mcsbw805glpo;
	u32 mcsbw805gmpo;
	u32 mcsbw805ghpo;
	/* TX beamforming RX path calibration, one word for 2.4 GHz and one per
	 * 5 GHz sub-band (l, m, h, u). */
	u16 rpcal2g;
	u16 rpcal5gb[4];
	u16 pdoffset40ma[3];
	u16 pdoffset80ma[3];
	u8 pdoffset2g40ma[3];	/* 4 bits, signed */
	u8 pdoffset2g40mvalid;
	/* Explicit per-rate-group power offsets of the bonded channels'
	 * sub-band rows (20-in-40, 20-in-80/160, 40-in-80, duplicate legacy),
	 * low-rate and high-rate halves, and the MCS 8-9 offsets; nibbles.
	 * Index 0..2 is the 5 GHz l/m/h band. */
	u16 mcslr5gpo[3];
	u16 sb20in40hrpo;
	u16 sb20in40lrpo;
	u16 sb20in80and160hr5gpo[3];
	u16 sb20in80and160lr5gpo[3];
	u16 sb40and80hr5gpo[3];
	u16 sb40and80lr5gpo[3];
	u16 dot11agduphrpo;
	u16 dot11agduplrpo;
	/* FEM / PA control block (SROM11_FEM_CFG1/2). femctrl selects the
	 * front-end module control scheme: a driver that programs the FEM
	 * control table must check it, not assume it.
	 */
	u8 tssiposslope2g;
	u8 epagain2g;
	u8 pdgain2g;
	u8 tworangetssi2g;
	u8 papdcap2g;
	u8 femctrl;
	u8 tssiposslope5g;
	u8 epagain5g;
	u8 pdgain5g;
	u8 tworangetssi5g;
	u8 papdcap5g;
	u8 gainctrlsph;
	/* TSSI floor: 0x3ff when the field is not programmed. */
	u16 tssifloor2g;
	u16 tssifloor5g[4];
};

/*
 * A SROM rev 11 antenna gain byte, agbg0 or aga0, in quarter dB: whole dB in
 * bits [5:0], signed, and quarter dB in bits [7:6]. The NVRAM variable holds
 * the same byte.
 */
static inline s8 ssbn_sprom_antgain_qdb(u8 raw)
{
	s8 gain = (s8)((raw & 0x3f) << 2) >> 2;

	return 4 * gain + (raw >> 6);
}

/* Information about the PCB the circuitry is soldered on. */
struct ssbn_boardinfo {
	u16 vendor;
	u16 type;
};


struct ssbn_device;
/* Lowlevel read/write operations on the device MMIO.
 * Internal, don't use that outside of ssb. */
struct ssbn_bus_ops {
	u8 (*read8)(struct ssbn_device *dev, u16 offset);
	u16 (*read16)(struct ssbn_device *dev, u16 offset);
	u32 (*read32)(struct ssbn_device *dev, u16 offset);
	void (*write8)(struct ssbn_device *dev, u16 offset, u8 value);
	void (*write16)(struct ssbn_device *dev, u16 offset, u16 value);
	void (*write32)(struct ssbn_device *dev, u16 offset, u32 value);
#ifdef CONFIG_SSBN_BLOCKIO
	void (*block_read)(struct ssbn_device *dev, void *buffer,
			   size_t count, u16 offset, u8 reg_width);
	void (*block_write)(struct ssbn_device *dev, const void *buffer,
			    size_t count, u16 offset, u8 reg_width);
#endif
};


/* Core-ID values. */
#define SSBN_DEV_CHIPCOMMON	0x800
#define SSBN_DEV_ILINE20		0x801
#define SSBN_DEV_SDRAM		0x803
#define SSBN_DEV_PCI		0x804
#define SSBN_DEV_MIPS		0x805
#define SSBN_DEV_ETHERNET	0x806
#define SSBN_DEV_V90		0x807
#define SSBN_DEV_USB11_HOSTDEV	0x808
#define SSBN_DEV_ADSL		0x809
#define SSBN_DEV_ILINE100	0x80A
#define SSBN_DEV_IPSEC		0x80B
#define SSBN_DEV_PCMCIA		0x80D
#define SSBN_DEV_INTERNAL_MEM	0x80E
#define SSBN_DEV_MEMC_SDRAM	0x80F
#define SSBN_DEV_EXTIF		0x811
#define SSBN_DEV_80211		0x812
#define SSBN_DEV_MIPS_3302	0x816
#define SSBN_DEV_USB11_HOST	0x817
#define SSBN_DEV_USB11_DEV	0x818
#define SSBN_DEV_USB20_HOST	0x819
#define SSBN_DEV_USB20_DEV	0x81A
#define SSBN_DEV_SDIO_HOST	0x81B
#define SSBN_DEV_ROBOSWITCH	0x81C
#define SSBN_DEV_PARA_ATA	0x81D
#define SSBN_DEV_SATA_XORDMA	0x81E
#define SSBN_DEV_ETHERNET_GBIT	0x81F
#define SSBN_DEV_PCIE		0x820
#define SSBN_DEV_MIMO_PHY	0x821
#define SSBN_DEV_SRAM_CTRLR	0x822
#define SSBN_DEV_MINI_MACPHY	0x823
#define SSBN_DEV_ARM_1176	0x824
#define SSBN_DEV_ARM_7TDMI	0x825
#define SSBN_DEV_ARM_CM3		0x82A

/* Vendor-ID values */
#define SSBN_VENDOR_BROADCOM	0x4243

/* Some kernel subsystems poke with dev->drvdata, so we must use the
 * following ugly workaround to get from struct device to struct ssbn_device */
struct __ssbn_dev_wrapper {
	struct device dev;
	struct ssbn_device *sdev;
};

struct ssbn_device {
	/* Having a copy of the ops pointer in each dev struct
	 * is an optimization. */
	const struct ssbn_bus_ops *ops;

	struct device *dev, *dma_dev;

	struct ssbn_bus *bus;
	struct ssbn_device_id id;

	u8 core_index;
	unsigned int irq;

	/* Internal-only stuff follows. */
	void *drvdata;		/* Per-device data */
	void *devtypedata;	/* Per-devicetype (eg 802.11) data */
};

/* Go from struct device to struct ssbn_device. */
static inline
struct ssbn_device * dev_to_ssb_dev(const struct device *dev)
{
	struct __ssbn_dev_wrapper *wrap;
	wrap = container_of(dev, struct __ssbn_dev_wrapper, dev);
	return wrap->sdev;
}

/* Device specific user data */
static inline
void ssbn_set_drvdata(struct ssbn_device *dev, void *data)
{
	dev->drvdata = data;
}
static inline
void * ssbn_get_drvdata(struct ssbn_device *dev)
{
	return dev->drvdata;
}

/* Devicetype specific user data. This is per device-type (not per device) */
void ssbn_set_devtypedata(struct ssbn_device *dev, void *data);
static inline
void * ssbn_get_devtypedata(struct ssbn_device *dev)
{
	return dev->devtypedata;
}


struct ssbn_driver {
	const char *name;
	const struct ssbn_device_id *id_table;

	int (*probe)(struct ssbn_device *dev, const struct ssbn_device_id *id);
	void (*remove)(struct ssbn_device *dev);
	int (*suspend)(struct ssbn_device *dev, pm_message_t state);
	int (*resume)(struct ssbn_device *dev);
	void (*shutdown)(struct ssbn_device *dev);

	struct device_driver drv;
};
#define drv_to_ssb_drv(_drv) container_of_const(_drv, struct ssbn_driver, drv)

extern int __ssbn_driver_register(struct ssbn_driver *drv, struct module *owner);
#define ssbn_driver_register(drv) \
	__ssbn_driver_register(drv, THIS_MODULE)

extern void ssbn_driver_unregister(struct ssbn_driver *drv);

/* The bus type and its hosts, set up by the init of the module they are in */
int ssbn_modinit(void);
void ssbn_modexit(void);




enum ssbn_bustype {
	SSBN_BUSTYPE_SSB,	/* This SSB bus is the system bus */
	SSBN_BUSTYPE_PCI,	/* SSB is connected to PCI bus */
	SSBN_BUSTYPE_PCMCIA,	/* SSB is connected to PCMCIA bus */
	SSBN_BUSTYPE_SDIO,	/* SSB is connected to SDIO bus */
};

/* board_vendor */
#define SSBN_BOARDVENDOR_BCM	0x14E4	/* Broadcom */
#define SSBN_BOARDVENDOR_DELL	0x1028	/* Dell */
#define SSBN_BOARDVENDOR_HP	0x0E11	/* HP */
/* board_type */
#define SSBN_BOARD_BCM94301CB	0x0406
#define SSBN_BOARD_BCM94301MP	0x0407
#define SSBN_BOARD_BU4309	0x040A
#define SSBN_BOARD_BCM94309CB	0x040B
#define SSBN_BOARD_BCM4309MP	0x040C
#define SSBN_BOARD_BU4306	0x0416
#define SSBN_BOARD_BCM94306MP	0x0418
#define SSBN_BOARD_BCM4309G	0x0421
#define SSBN_BOARD_BCM4306CB	0x0417
#define SSBN_BOARD_BCM94306PC	0x0425	/* pcmcia 3.3v 4306 card */
#define SSBN_BOARD_BCM94306CBSG	0x042B	/* with SiGe PA */
#define SSBN_BOARD_PCSG94306	0x042D	/* with SiGe PA */
#define SSBN_BOARD_BU4704SD	0x042E	/* with sdram */
#define SSBN_BOARD_BCM94704AGR	0x042F	/* dual 11a/11g Router */
#define SSBN_BOARD_BCM94308MP	0x0430	/* 11a-only minipci */
#define SSBN_BOARD_BU4318	0x0447
#define SSBN_BOARD_CB4318	0x0448
#define SSBN_BOARD_MPG4318	0x0449
#define SSBN_BOARD_MP4318	0x044A
#define SSBN_BOARD_SD4318	0x044B
#define SSBN_BOARD_BCM94306P	0x044C	/* with SiGe */
#define SSBN_BOARD_BCM94303MP	0x044E
#define SSBN_BOARD_BCM94306MPM	0x0450
#define SSBN_BOARD_BCM94306MPL	0x0453
#define SSBN_BOARD_PC4303	0x0454	/* pcmcia */
#define SSBN_BOARD_BCM94306MPLNA	0x0457
#define SSBN_BOARD_BCM94306MPH	0x045B
#define SSBN_BOARD_BCM94306PCIV	0x045C
#define SSBN_BOARD_BCM94318MPGH	0x0463
#define SSBN_BOARD_BU4311	0x0464
#define SSBN_BOARD_BCM94311MC	0x0465
#define SSBN_BOARD_BCM94311MCAG	0x0466
/* 4321 boards */
#define SSBN_BOARD_BU4321	0x046B
#define SSBN_BOARD_BU4321E	0x047C
#define SSBN_BOARD_MP4321	0x046C
#define SSBN_BOARD_CB2_4321	0x046D
#define SSBN_BOARD_CB2_4321_AG	0x0066
#define SSBN_BOARD_MC4321	0x046E
/* 4325 boards */
#define SSBN_BOARD_BCM94325DEVBU	0x0490
#define SSBN_BOARD_BCM94325BGABU	0x0491
#define SSBN_BOARD_BCM94325SDGWB	0x0492
#define SSBN_BOARD_BCM94325SDGMDL	0x04AA
#define SSBN_BOARD_BCM94325SDGMDL2	0x04C6
#define SSBN_BOARD_BCM94325SDGMDL3	0x04C9
#define SSBN_BOARD_BCM94325SDABGWBA	0x04E1
/* 4322 boards */
#define SSBN_BOARD_BCM94322MC	0x04A4
#define SSBN_BOARD_BCM94322USB	0x04A8	/* dualband */
#define SSBN_BOARD_BCM94322HM	0x04B0
#define SSBN_BOARD_BCM94322USB2D	0x04Bf	/* single band discrete front end */
/* 4312 boards */
#define SSBN_BOARD_BU4312	0x048A
#define SSBN_BOARD_BCM4312MCGSG	0x04B5
/* chip_package */
#define SSBN_CHIPPACK_BCM4712S	1	/* Small 200pin 4712 */
#define SSBN_CHIPPACK_BCM4712M	2	/* Medium 225pin 4712 */
#define SSBN_CHIPPACK_BCM4712L	0	/* Large 340pin 4712 */

#include <ssb-next/ssbn_driver_chipcommon.h>
#include <ssb-next/ssbn_driver_mips.h>
#include <ssb-next/ssbn_driver_extif.h>
#include <ssb-next/ssbn_driver_pci.h>

struct ssbn_bus {
	/* The MMIO area. */
	void __iomem *mmio;

	const struct ssbn_bus_ops *ops;

	/* The core currently mapped into the MMIO window.
	 * Not valid on all host-buses. So don't use outside of SSB. */
	struct ssbn_device *mapped_device;
	union {
		/* Currently mapped PCMCIA segment. (bustype == SSBN_BUSTYPE_PCMCIA only) */
		u8 mapped_pcmcia_seg;
		/* Current SSB base address window for SDIO. */
		u32 sdio_sbaddr;
	};
	/* Lock for core and segment switching.
	 * On PCMCIA-host busses this is used to protect the whole MMIO access. */
	spinlock_t bar_lock;

	/* The host-bus this backplane is running on. */
	enum ssbn_bustype bustype;
	/* Pointers to the host-bus. Check bustype before using any of these pointers. */
	union {
		/* Pointer to the PCI bus (only valid if bustype == SSBN_BUSTYPE_PCI). */
		struct pci_dev *host_pci;
		/* Pointer to the PCMCIA device (only if bustype == SSBN_BUSTYPE_PCMCIA). */
		struct pcmcia_device *host_pcmcia;
		/* Pointer to the SDIO device (only if bustype == SSBN_BUSTYPE_SDIO). */
		struct sdio_func *host_sdio;
	};

	/* See enum ssbn_quirks */
	unsigned int quirks;

#ifdef CONFIG_SSBN_SPROM
	/* Mutex to protect the SPROM writing. */
	struct mutex sprom_mutex;
#endif

	/* ID information about the Chip. */
	u16 chip_id;
	u8 chip_rev;
	u16 sprom_offset;
	u16 sprom_size;		/* number of words in sprom */
	u8 chip_package;

	/* List of devices (cores) on the backplane. */
	struct ssbn_device devices[SSBN_MAX_NR_CORES];
	u8 nr_devices;

	/* Software ID number for this bus. */
	unsigned int busnumber;

	/* The ChipCommon device (if available). */
	struct ssbn_chipcommon chipco;
	/* The PCI-core device (if available). */
	struct ssbn_pcicore pcicore;
	/* The MIPS-core device (if available). */
	struct ssbn_mipscore mipscore;
	/* The EXTif-core device (if available). */
	struct ssbn_extif extif;

	/* The following structure elements are not available in early
	 * SSB initialization. Though, they are available for regular
	 * registered drivers at any stage. So be careful when
	 * using them in the ssb core code. */

	/* ID information about the PCB. */
	struct ssbn_boardinfo boardinfo;
	/* Contents of the SPROM. */
	struct ssbn_sprom sprom;
	/* If the board has a cardbus slot, this is set to true. */
	bool has_cardbus_slot;

#ifdef CONFIG_SSBN_EMBEDDED
	/* Lock for GPIO register access. */
	spinlock_t gpio_lock;
	struct platform_device *watchdog;
#endif /* EMBEDDED */
#ifdef CONFIG_SSBN_DRIVER_GPIO
	struct gpio_chip gpio;
	struct irq_domain *irq_domain;
#endif /* DRIVER_GPIO */

	/* Internal-only stuff follows. Do not touch. */
	struct list_head list;
	/* Is the bus already powered up? */
	bool powered_up;
	int power_warn_count;
};

enum ssbn_quirks {
	/* SDIO connected card requires performing a read after writing a 32-bit value */
	SSBN_QUIRK_SDIO_READ_AFTER_WRITE32	= BIT(0),
};

/* The initialization-invariants. */
struct ssbn_init_invariants {
	/* Versioning information about the PCB. */
	struct ssbn_boardinfo boardinfo;
	/* The SPROM information. That's either stored in an
	 * EEPROM or NVRAM on the board. */
	struct ssbn_sprom sprom;
	/* If the board has a cardbus slot, this is set to true. */
	bool has_cardbus_slot;
};
/* Type of function to fetch the invariants. */
typedef int (*ssbn_invariants_func_t)(struct ssbn_bus *bus,
				     struct ssbn_init_invariants *iv);

/* Register SoC bus. */
extern int ssbn_bus_host_soc_register(struct ssbn_bus *bus,
				     unsigned long baseaddr);
#ifdef CONFIG_SSBN_PCIHOST
extern int ssbn_bus_pcibus_register(struct ssbn_bus *bus,
				   struct pci_dev *host_pci);
#endif /* CONFIG_SSBN_PCIHOST */
#ifdef CONFIG_SSBN_PCMCIAHOST
extern int ssbn_bus_pcmciabus_register(struct ssbn_bus *bus,
				      struct pcmcia_device *pcmcia_dev,
				      unsigned long baseaddr);
#endif /* CONFIG_SSBN_PCMCIAHOST */
#ifdef CONFIG_SSBN_SDIOHOST
extern int ssbn_bus_sdiobus_register(struct ssbn_bus *bus,
				    struct sdio_func *sdio_func,
				    unsigned int quirks);
#endif /* CONFIG_SSBN_SDIOHOST */


extern void ssbn_bus_unregister(struct ssbn_bus *bus);

/* Does the device have an SPROM? */
extern bool ssbn_is_sprom_available(struct ssbn_bus *bus);

/* Set a fallback SPROM.
 * See kdoc at the function definition for complete documentation. */
/* Suspend a SSB bus.
 * Call this from the parent bus suspend routine. */
extern int ssbn_bus_suspend(struct ssbn_bus *bus);
/* Resume a SSB bus.
 * Call this from the parent bus resume routine. */
extern int ssbn_bus_resume(struct ssbn_bus *bus);

extern u32 ssbn_clockspeed(struct ssbn_bus *bus);

/* Is the device enabled in hardware? */
int ssbn_device_is_enabled(struct ssbn_device *dev);
/* Enable a device and pass device-specific SSBN_TMSLOW flags.
 * If no device-specific flags are available, use 0. */
void ssbn_device_enable(struct ssbn_device *dev, u32 core_specific_flags);
/* Disable a device in hardware and pass SSBN_TMSLOW flags (if any). */
void ssbn_device_disable(struct ssbn_device *dev, u32 core_specific_flags);


/* Device MMIO register read/write functions. */
static inline u8 ssbn_read8(struct ssbn_device *dev, u16 offset)
{
	return dev->ops->read8(dev, offset);
}
static inline u16 ssbn_read16(struct ssbn_device *dev, u16 offset)
{
	return dev->ops->read16(dev, offset);
}
static inline u32 ssbn_read32(struct ssbn_device *dev, u16 offset)
{
	return dev->ops->read32(dev, offset);
}
static inline void ssbn_write8(struct ssbn_device *dev, u16 offset, u8 value)
{
	dev->ops->write8(dev, offset, value);
}
static inline void ssbn_write16(struct ssbn_device *dev, u16 offset, u16 value)
{
	dev->ops->write16(dev, offset, value);
}
static inline void ssbn_write32(struct ssbn_device *dev, u16 offset, u32 value)
{
	dev->ops->write32(dev, offset, value);
}
#ifdef CONFIG_SSBN_BLOCKIO
static inline void ssbn_block_read(struct ssbn_device *dev, void *buffer,
				  size_t count, u16 offset, u8 reg_width)
{
	dev->ops->block_read(dev, buffer, count, offset, reg_width);
}

static inline void ssbn_block_write(struct ssbn_device *dev, const void *buffer,
				   size_t count, u16 offset, u8 reg_width)
{
	dev->ops->block_write(dev, buffer, count, offset, reg_width);
}
#endif /* CONFIG_SSBN_BLOCKIO */


/* The SSB DMA API. Use this API for any DMA operation on the device.
 * This API basically is a wrapper that calls the correct DMA API for
 * the host device type the SSB device is attached to. */

/* Translation (routing) bits that need to be ORed to DMA
 * addresses before they are given to a device. */
extern u32 ssbn_dma_translation(struct ssbn_device *dev);
#define SSBN_DMA_TRANSLATION_MASK	0xC0000000

#ifdef CONFIG_SSBN_PCIHOST
/* PCI-host wrapper driver */
extern int ssbn_pcihost_register(struct pci_driver *driver);
static inline void ssbn_pcihost_unregister(struct pci_driver *driver)
{
	pci_unregister_driver(driver);
}

static inline
void ssbn_pcihost_set_power_state(struct ssbn_device *sdev, pci_power_t state)
{
	if (sdev->bus->bustype == SSBN_BUSTYPE_PCI)
		pci_set_power_state(sdev->bus->host_pci, state);
}
#else
static inline void ssbn_pcihost_unregister(struct pci_driver *driver)
{
}

static inline
void ssbn_pcihost_set_power_state(struct ssbn_device *sdev, pci_power_t state)
{
}
#endif /* CONFIG_SSBN_PCIHOST */


/* If a driver is shutdown or suspended, call this to signal
 * that the bus may be completely powered down. SSB will decide,
 * if it's really time to power down the bus, based on if there
 * are other devices that want to run. */
extern int ssbn_bus_may_powerdown(struct ssbn_bus *bus);
/* Before initializing and enabling a device, call this to power-up the bus.
 * If you want to allow use of dynamic-power-control, pass the flag.
 * Otherwise static always-on powercontrol will be used. */
extern int ssbn_bus_powerup(struct ssbn_bus *bus, bool dynamic_pctl);

extern void ssbn_commit_settings(struct ssbn_bus *bus);

/* Various helper functions */
extern u32 ssbn_admatch_base(u32 adm);
extern u32 ssbn_admatch_size(u32 adm);

/* PCI device mapping and fixup routines.
 * Called from the architecture pcibios init code.
 * These are only available on SSBN_EMBEDDED configurations. */
#ifdef CONFIG_SSBN_EMBEDDED
int ssbn_pcibios_plat_dev_init(struct pci_dev *dev);
int ssbn_pcibios_map_irq(const struct pci_dev *dev, u8 slot, u8 pin);
#endif /* CONFIG_SSBN_EMBEDDED */

#endif /* LINUX_SSBN_H_ */
