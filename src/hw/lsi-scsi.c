// (qemu-emulated) lsi53c895a boot support.
//
// Copyright (C) 2012 Red Hat Inc.
//
// Authors:
//  Gerd Hoffmann <kraxel@redhat.com>
//
// based on virtio-scsi.c which is written by:
//  Paolo Bonzini <pbonzini@redhat.com>
//
// This file may be distributed under the terms of the GNU LGPLv3 license.

#include "biosvar.h" // GET_GLOBALFLAT
#include "block.h" // struct drive_s
#include "blockcmd.h" // scsi_drive_setup
#include "config.h" // CONFIG_*
#include "byteorder.h" // cpu_to_*
#include "fw/paravirt.h" // runningOnQEMU
#include "malloc.h" // free
#include "output.h" // dprintf
#include "pcidevice.h" // foreachpci
#include "pci.h" // pci_config_readl
#include "pci_ids.h" // PCI_DEVICE_ID_VIRTIO_BLK
#include "pci_regs.h" // PCI_VENDOR_ID
#include "stacks.h" // run_thread
#include "std/disk.h" // DISK_RET_SUCCESS
#include "string.h" // memset
#include "util.h" // usleep

#define LSI_REG_DSTAT     0x0c
#define LSI_REG_SSTAT1    0x0e
#define LSI_REG_ISTAT0    0x14
#define LSI_REG_ISTAT1    0x15
#define LSI_REG_DSP0      0x2c
#define LSI_REG_DSP1      0x2d
#define LSI_REG_DSP2      0x2e
#define LSI_REG_DSP3      0x2f
#define LSI_REG_DMODE     0x38
#define LSI_REG_DIEN      0x39
#define LSI_REG_DCNTL     0x3b
#define LSI_REG_SIEN0     0x40
#define LSI_REG_SIEN1     0x41
#define LSI_REG_SIST0     0x42
#define LSI_REG_SIST1     0x43
#define LSI_REG_CCNTL1    0x57

#define LSI_ISTAT0_DIP    0x01
#define LSI_ISTAT0_SIP    0x02
#define LSI_ISTAT0_INTF   0x04
#define LSI_ISTAT0_CON    0x08
#define LSI_ISTAT0_SEM    0x10
#define LSI_ISTAT0_SIGP   0x20
#define LSI_ISTAT0_SRST   0x40
#define LSI_ISTAT0_ABRT   0x80

#define LSI_ISTAT1_SRUN   0x02
#define LSI_DMODE_MAN     0x01
#define LSI_DMODE_DIOM    0x10
#define LSI_DMODE_SIOM    0x20
#define LSI_DCNTL_SSM     0x10

#define LSI_SIST0_MA      0x80  // phase mismatch
#define LSI_SSTAT1_PHASE  0x07  // latched SCSI phase (MSG, C/D, I/O)
#define LSI_PHASE_STATUS  0x03

/* index of the "status" instruction in the script below */
#define LSI_SCRIPT_STATUS 16

/* Bounded poll deadline: 10 s wall clock backed by 2,000,000 x usleep(5)
 * for the case where timer ticks are unavailable. */
#define LSI_OP_TIMEOUT_MS 10000
#define LSI_OP_MAX_POLLS  2000000

#define LSI_NUM_TARGETS   7
#define LSI_ALL_TARGETS   ((1 << LSI_NUM_TARGETS) - 1)
#define LSI_MAX_HBA       8

struct lsi_ua_s {
    u16 bdf;
    u8 used;
    u8 pending;
};
static struct lsi_ua_s lsi_ua[LSI_MAX_HBA];
static int lsi_in_recovery;

static u8 *
lsi_ua_slot(u16 bdf)
{
    int i;
    for (i = 0; i < LSI_MAX_HBA; i++)
        if (lsi_ua[i].used && lsi_ua[i].bdf == bdf)
            return &lsi_ua[i].pending;
    for (i = 0; i < LSI_MAX_HBA; i++) {
        if (!lsi_ua[i].used) {
            lsi_ua[i].used = 1;
            lsi_ua[i].bdf = bdf;
            lsi_ua[i].pending = 0;
            return &lsi_ua[i].pending;
        }
    }
    return &lsi_ua[LSI_MAX_HBA - 1].pending;
}

struct lsi_lun_s {
    struct drive_s drive;
    struct pci_device *pci;
    u32 iobase;
    u8 target;
    u8 lun;
};

/*
 * The OS may re-size and re-assign the PCI BARs of the controller, or
 * temporarily switch off I/O decoding, and afterwards call the firmware
 * for boot I/O again (e.g. offline diagnostics via IODC ENTRY_IO).  Do
 * not trust the cached I/O base: re-read BAR0 and make sure that I/O
 * space and bus mastering are enabled before touching the chip.
 */
static u32
lsi_scsi_revalidate_iobase(struct lsi_lun_s *llun_gf, u32 iobase)
{
    u16 bdf = GET_GLOBALFLAT(llun_gf->drive.cntl_id);
    u32 bar = pci_config_readl(bdf, PCI_BASE_ADDRESS_0);

    if (!(bar & PCI_BASE_ADDRESS_SPACE_IO))
        return iobase;
    bar &= PCI_BASE_ADDRESS_IO_MASK;
    if (!bar || bar > 0xffff)
        return iobase;

    u16 cmd = pci_config_readw(bdf, PCI_COMMAND);
    u16 want = PCI_COMMAND_IO | PCI_COMMAND_MASTER;
    if ((cmd & want) != want) {
        dprintf(3, "lsi: PCI command 0x%x, re-enabling I/O and master\n", cmd);
        pci_config_maskw(bdf, PCI_COMMAND, 0, want);
    }
    if (bar != iobase)
        dprintf(3, "lsi: I/O BAR moved from 0x%x to 0x%x\n", iobase, bar);
    return bar;
}

/*
 * Reset the controller via ISTAT0.SRST and explicitly release SRST.
 * Mark targets on this controller for post-reset UNIT ATTENTION drain in
 * case an older emulator still cold-resets the SCSI bus on SRST.
 */
static void
lsi_reset_chip(u32 iobase, u16 bdf)
{
    outb(LSI_ISTAT0_SRST, iobase + LSI_REG_ISTAT0);
    outb(0, iobase + LSI_REG_ISTAT0);
    *lsi_ua_slot(bdf) = LSI_ALL_TARGETS;
}

/*
 * Check via non-destructive register reads whether an OS driver left the
 * controller running SCRIPTS, in manual/single-step mode, with pending or
 * enabled interrupts, with I/O-space DMA routing, or with 64-bit block move
 * flags armed. If so, reset the chip before starting firmware SCRIPTS and
 * drain any post-reset UNIT ATTENTION on the target.
 */
static void
lsi_pre_op_recover(struct disk_op_s *op, u32 iobase, u16 bdf, u16 target)
{
    if (lsi_in_recovery)
        return;

    u8 istat0 = inb(iobase + LSI_REG_ISTAT0);
    u8 istat1 = inb(iobase + LSI_REG_ISTAT1);
    u8 dmode = inb(iobase + LSI_REG_DMODE);
    u8 dcntl = inb(iobase + LSI_REG_DCNTL);
    u8 dien = inb(iobase + LSI_REG_DIEN);
    u8 sien0 = inb(iobase + LSI_REG_SIEN0);
    u8 sien1 = inb(iobase + LSI_REG_SIEN1);
    u8 ccntl1 = inb(iobase + LSI_REG_CCNTL1);

    /* Unmapped PCI I/O reads 0xff; do not treat that as active chip state. */
    if (istat0 == 0xff && istat1 == 0xff && dmode == 0xff && dcntl == 0xff)
        return;

    const char *why = NULL;
    if (istat1 & LSI_ISTAT1_SRUN)
        why = "SRUN";
    else if (dmode & LSI_DMODE_MAN)
        why = "MAN";
    else if (dcntl & LSI_DCNTL_SSM)
        why = "SSM";
    else if (istat0 & (LSI_ISTAT0_DIP | LSI_ISTAT0_SIP))
        why = "INTR";
    else if (istat0 & LSI_ISTAT0_INTF)
        why = "INTF";
    else if (dmode & (LSI_DMODE_SIOM | LSI_DMODE_DIOM))
        why = "IOM";
    else if (ccntl1)
        why = "CCNTL1";
    else if (dien)
        why = "DIEN";
    else if (sien0 || sien1)
        why = "SIEN";

    if (why) {
        dprintf(3, "lsi: recovering controller (%s) istat0=0x%02x istat1=0x%02x"
                   " dmode=0x%02x dcntl=0x%02x dien=0x%02x sien0=0x%02x"
                   " sien1=0x%02x ccntl1=0x%02x tgt=%d\n",
                why, istat0, istat1, dmode, dcntl, dien, sien0, sien1, ccntl1,
                target);
        lsi_reset_chip(iobase, bdf);
    }

    if (dien)
        outb(0, iobase + LSI_REG_DIEN);
    if (sien0)
        outb(0, iobase + LSI_REG_SIEN0);
    if (sien1)
        outb(0, iobase + LSI_REG_SIEN1);

    u8 *ua = lsi_ua_slot(bdf);
    if (target < LSI_NUM_TARGETS && (*ua & (1 << target))) {
        struct disk_op_s dop;
        *ua &= ~(1 << target);
        memset(&dop, 0, sizeof(dop));
        dop.drive_fl = op->drive_fl;
        lsi_in_recovery = 1;
        int ret = scsi_is_ready(&dop);
        lsi_in_recovery = 0;
        dprintf(3, "lsi: drained post-reset UA tgt=%d ret=%d\n", target, ret);
    }
}

/*
 * Reset the controller before returning on poll timeout so SCRIPTS cannot
 * DMA into the stack frame of lsi_scsi_process_op() after it returns.
 */
static int
lsi_op_timeout(u32 iobase, u16 bdf, u16 target, u32 polls)
{
    u8 istat0 = inb(iobase + LSI_REG_ISTAT0);
    u8 istat1 = inb(iobase + LSI_REG_ISTAT1);
    u8 dmode = inb(iobase + LSI_REG_DMODE);
    u8 dcntl = inb(iobase + LSI_REG_DCNTL);

    dprintf(3, "lsi: op timeout tgt=%d polls=%u istat0=0x%02x istat1=0x%02x"
               " dmode=0x%02x dcntl=0x%02x\n",
            target, polls, istat0, istat1, dmode, dcntl);
    lsi_reset_chip(iobase, bdf);
    return DISK_RET_ETIMEOUT;
}

int
lsi_scsi_process_op(struct disk_op_s *op)
{
    if (!CONFIG_LSI_SCSI)
        return DISK_RET_EBADTRACK;
    struct lsi_lun_s *llun_gf =
        container_of(op->drive_fl, struct lsi_lun_s, drive);
    u16 target = GET_GLOBALFLAT(llun_gf->target);
    u16 lun = GET_GLOBALFLAT(llun_gf->lun);
    u8 cdbcmd[16];
    int blocksize = scsi_fill_cmd(op, cdbcmd, sizeof(cdbcmd));
    if (blocksize < 0)
        return default_process_op(op);
    u32 iobase = GET_GLOBALFLAT(llun_gf->iobase);
    iobase = lsi_scsi_revalidate_iobase(llun_gf, iobase);
    u16 bdf = GET_GLOBALFLAT(llun_gf->drive.cntl_id);
    lsi_pre_op_recover(op, iobase, bdf, target);
    u32 dma = ((scsi_is_read(op) ? 0x01000000 : 0x00000000) |
               (op->count * blocksize));
    u8 msgout[] = {
        0x80 | lun,                 // select lun
        0x08,
    };
    u8 status = 0xff;
    u8 msgin_tmp[2];
    u8 msgin = 0xff;

    u32 script[] = {
        /* select target, send scsi command */
        0x40000000 | target << 16,  // select target
        0x00000000,
        0x06000001,                 // msgout
        (u32)MAKE_FLATPTR(GET_SEG(SS), &msgout),
        0x02000010,                 // scsi command
        (u32)MAKE_FLATPTR(GET_SEG(SS), cdbcmd),

        /* handle disconnect */
        0x87820000,                 // phase == msgin ?
        0x00000018,
        0x07000002,                 // msgin
        (u32)MAKE_FLATPTR(GET_SEG(SS), &msgin_tmp),
        0x50000000,                 // re-select
        0x00000000,
        0x07000002,                 // msgin
        (u32)MAKE_FLATPTR(GET_SEG(SS), &msgin_tmp),

        /* dma data, get status, raise irq */
        dma,                        // dma data
        (u32)op->buf_fl,
        0x03000001,                 // status (LSI_SCRIPT_STATUS)
        (u32)MAKE_FLATPTR(GET_SEG(SS), &status),
        0x07000001,                 // msgin
        (u32)MAKE_FLATPTR(GET_SEG(SS), &msgin),
        0x98080000,                 // dma irq
        0x00000000,
    };
    u32 dsp = (u32)MAKE_FLATPTR(GET_SEG(SS), &script);

    /* convert to little endian for PCI */
    convert_to_le32(script, sizeof(script));

    outb(dsp         & 0xff, iobase + LSI_REG_DSP0);
    outb((dsp >>  8) & 0xff, iobase + LSI_REG_DSP1);
    outb((dsp >> 16) & 0xff, iobase + LSI_REG_DSP2);
    outb((dsp >> 24) & 0xff, iobase + LSI_REG_DSP3);

    struct wait_t deadline;
    int use_timer = 0;
    u32 polls = 0;
    if (ticks_from_ms(10) != 0) {
        timer_calc2_ms(&deadline, LSI_OP_TIMEOUT_MS);
        use_timer = 1;
    }

    int restarted = 0;
    for (;;) {
        u8 dstat = inb(iobase + LSI_REG_DSTAT);
        u8 sist0 = inb(iobase + LSI_REG_SIST0);
        u8 sist1 = inb(iobase + LSI_REG_SIST1);
        if (sist0 == LSI_SIST0_MA && !sist1 && !restarted &&
            (inb(iobase + LSI_REG_SSTAT1) & LSI_SSTAT1_PHASE)
            == LSI_PHASE_STATUS) {
            /*
             * The target went to the status phase before all data was
             * transferred, e.g. a tape record shorter than the buffer,
             * or a command which ends in CHECK CONDITION.  Continue at
             * the status instruction, so that the command completes and
             * the bus is released.  The caller learns the residue from
             * the sense data, if it needs it.
             */
            u32 st = dsp + LSI_SCRIPT_STATUS * sizeof(u32);
            restarted = 1;
            outb(st         & 0xff, iobase + LSI_REG_DSP0);
            outb((st >>  8) & 0xff, iobase + LSI_REG_DSP1);
            outb((st >> 16) & 0xff, iobase + LSI_REG_DSP2);
            outb((st >> 24) & 0xff, iobase + LSI_REG_DSP3);
            continue;
        }
        if (sist0 || sist1) {
            goto fail;
        }
        if (dstat & 0x04) {
            break;
        }
        if (++polls >= LSI_OP_MAX_POLLS
            || (use_timer && timer_check2(&deadline))) {
            return lsi_op_timeout(iobase, bdf, target, polls);
        }
        usleep(5);
    }

    if (msgin == 0 && status == 0) {
        return DISK_RET_SUCCESS;
    }

fail:
    return DISK_RET_EBADTRACK;
}

static void
lsi_scsi_init_lun(struct lsi_lun_s *llun, struct pci_device *pci, u32 iobase,
                  u8 target, u8 lun)
{
    memset(llun, 0, sizeof(*llun));
    llun->drive.type = DTYPE_LSI_SCSI;
    llun->drive.max_bytes_transfer = 4*1024*1024;   /* 4 MB */
    llun->drive.cntl_id = pci->bdf;
    llun->pci = pci;
    llun->target = target;
    llun->lun = lun;
    llun->iobase = iobase;
}

static int
lsi_scsi_add_lun(u32 lun, struct drive_s *tmpl_drv)
{
    struct lsi_lun_s *tmpl_llun =
        container_of(tmpl_drv, struct lsi_lun_s, drive);
    struct lsi_lun_s *llun = malloc_fseg(sizeof(*llun));
    if (!llun) {
        warn_noalloc();
        return -1;
    }
    lsi_scsi_init_lun(llun, tmpl_llun->pci, tmpl_llun->iobase,
                      tmpl_llun->target, lun);

    boot_lchs_find_scsi_device(llun->pci, llun->target, llun->lun,
                               &(llun->drive.lchs));
    char *name = znprintf(MAXDESCSIZE, "lsi %pP %d:%d",
                          llun->pci, llun->target, llun->lun);
    int prio = bootprio_find_scsi_device(llun->pci, llun->target, llun->lun);
    int ret = scsi_drive_setup(&llun->drive, name, prio, llun->target, llun->lun);
    free(name);
    if (ret)
        goto fail;
    return 0;

fail:
    free(llun);
    return -1;
}

static void
lsi_scsi_scan_target(struct pci_device *pci, u32 iobase, u8 target)
{
    struct lsi_lun_s llun0;

    lsi_scsi_init_lun(&llun0, pci, iobase, target, 0);

    if (scsi_rep_luns_scan(&llun0.drive, lsi_scsi_add_lun) < 0)
        scsi_sequential_scan(&llun0.drive, 8, lsi_scsi_add_lun);
}

static void
init_lsi_scsi(void *data)
{
    struct pci_device *pci = data;
    u32 iobase = pci_enable_iobar(pci, PCI_BASE_ADDRESS_0);
    if (!iobase)
        return;
    pci_enable_busmaster(pci);

    dprintf(1, "found lsi53c895a at %pP, io @ %x\n", pci, iobase);

    // reset
    outb(LSI_ISTAT0_SRST, iobase + LSI_REG_ISTAT0);
    outb(0, iobase + LSI_REG_ISTAT0);

    int i;
    for (i = 0; i < 7; i++)
        lsi_scsi_scan_target(pci, iobase, i);
}

static int
lsi_scsi_pci_match(struct pci_device *pci)
{
    if (pci->vendor != PCI_VENDOR_ID_LSI_LOGIC)
        return 0;
    switch (pci->device) {
    case PCI_DEVICE_ID_LSI_53C895A:
    case PCI_DEVICE_ID_NCR_53C810:
        return 1;
    default:
        return 0;
    }
}

void
lsi_scsi_setup(void)
{
    ASSERT32FLAT();
    if (!CONFIG_LSI_SCSI || !runningOnQEMU())
        return;

    dprintf(3, "init lsi53c8xx\n");

    struct pci_device *pci;
    foreachpci(pci) {
        if (!lsi_scsi_pci_match(pci))
            continue;
        run_thread(init_lsi_scsi, pci);
    }
}
