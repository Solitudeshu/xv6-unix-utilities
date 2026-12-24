//
// A driver for qemu's "tulip" DEC 21143 NIC.
//
// see: Digital Semiconductor 21143 PCI/CardBus 10/100-Mb/s Ethernet
//      LAN Controller Hardware Reference Manual
//

#include "types.h"
#include "param.h"
#include "memlayout.h"
#include "riscv.h"
#include "spinlock.h"
#include "proc.h"
#include "defs.h"
#include "net.h"
enum {
  TX_RING_SIZE = 4,
  RX_RING_SIZE = 4,
  RX_BUFFER_SIZE = 1020,

  CSR_TX_POLL = 1,
  CSR_RX_POLL = 2,
  RX_FRAME_LEN_SHIFT = 16,
  RX_FRAME_LEN_MASK = 0x3fff,
  ETH_FCS_SIZE = 4,
  CSR_STATUS = 5,
  TX_BUFFER_MAX = 0x7ff,
  CSR_RX_RING = 3,
  CSR_TX_RING = 4,
  CSR_OP_MODE = 6,
  CSR_INT_ENABLE = 7,
};

#define DESC_OWN    (1U << 31)
#define TX_END_RING (1U << 25)
#define TX_FIRST    (1U << 29)
#define TX_LAST     (1U << 30)
#define TX_INT      (1U << 31)
#define RX_END_RING (1U << 25)
#define RX_FIRST    (1U << 9)
#define RX_LAST     (1U << 8)
#define RX_ERROR    (1U << 15)

#define CSR5_RI     (1U << 6)
#define CSR5_TI     (1U << 0)

#define CSR7_NIE    (1U << 16)
#define CSR7_RIE    (1U << 6)
#define CSR7_TIE    (1U << 0)

#define CSR6_MBO    (1U << 25)
#define CSR6_ST     (1U << 13)
#define CSR6_PR     (1U << 6)
#define CSR6_SR     (1U << 1)

struct tulip_tx_desc {
  uint32 tdes0;
  uint32 tdes1;
  uint32 tdes2;
  uint32 tdes3;
};

struct tulip_rx_desc {
  uint32 rdes0;
  uint32 rdes1;
  uint32 rdes2;
  uint32 rdes3;
};

static volatile struct tulip_tx_desc tx_ring[TX_RING_SIZE]
  __attribute__((aligned(16)));
static volatile struct tulip_rx_desc rx_ring[RX_RING_SIZE]
  __attribute__((aligned(16)));
static volatile uint64 *tulip_csrs;

static struct spinlock tx_lock;
static int tx_next;
static int rx_next;
static char *tx_buffers[TX_RING_SIZE];

static void
tulip_write_csr(int reg, uint32 value)
{
  *(volatile uint32 *)&tulip_csrs[reg] = value;
}

//
// called by pci_init().
// csrs is the memory address at which the
// tulip's 16 command and status registers (CSRs) are mapped.
//
void
tulip_init(volatile uint64 *csrs)
{
  tulip_csrs = csrs;
  initlock(&tx_lock, "tulip_tx");
  tx_ring[TX_RING_SIZE - 1].tdes1 = TX_END_RING;

  for (int i = 0; i < RX_RING_SIZE; i++) {
    char *buf = kalloc();
    if (buf == 0)
      panic("tulip: cannot allocate RX buffer");

    rx_ring[i].rdes2 = (uint32)(uint64)buf;
    rx_ring[i].rdes1 = RX_BUFFER_SIZE;
    if (i == RX_RING_SIZE - 1)
      rx_ring[i].rdes1 |= RX_END_RING;

    rx_ring[i].rdes0 = DESC_OWN;
  }

  __sync_synchronize();

  tulip_write_csr(CSR_RX_RING, (uint32)(uint64)rx_ring);
  tulip_write_csr(CSR_TX_RING, (uint32)(uint64)tx_ring);
  tulip_write_csr(CSR_INT_ENABLE, CSR7_NIE | CSR7_RIE | CSR7_TIE);
  tulip_write_csr(CSR_OP_MODE, CSR6_MBO | CSR6_ST | CSR6_PR | CSR6_SR);
}


// The caller holds tx_lock.
static void
tulip_tx_reclaim(int slot)
{
  if (tx_buffers[slot] == 0 || (tx_ring[slot].tdes0 & DESC_OWN))
    return;

  __sync_synchronize();
  kfree(tx_buffers[slot]);
  tx_buffers[slot] = 0;
}

// Success transfers ownership of buf to the driver.
// On error the caller still owns buf.
int
tulip_xmit(char *buf, int len)
{
  if (buf == 0 || len <= 0 || len > TX_BUFFER_MAX)
    return -1;

  acquire(&tx_lock);

  int slot = tx_next;
  volatile struct tulip_tx_desc *desc = &tx_ring[slot];
  if (desc->tdes0 & DESC_OWN) {
    release(&tx_lock);
    return -1;
  }

  // Reclaim the prior frame if the completion IRQ has not done so yet.
  tulip_tx_reclaim(slot);

  tx_buffers[slot] = buf;
  desc->tdes2 = (uint32)(uint64)buf;
  desc->tdes1 = (desc->tdes1 & TX_END_RING)
                | TX_FIRST | TX_LAST | TX_INT | (uint32)len;

  __sync_synchronize();
  desc->tdes0 = DESC_OWN;
  tx_next = (slot + 1) % TX_RING_SIZE;

  __sync_synchronize();
  tulip_write_csr(CSR_TX_POLL, 1);
  release(&tx_lock);
  return 0;
}

static void
tulip_recv(void)
{
  for (;;) {
    volatile struct tulip_rx_desc *desc = &rx_ring[rx_next];
    uint32 status = desc->rdes0;

    if (status & DESC_OWN)
      break;

    __sync_synchronize();
    char *buf = (char *)(uint64)desc->rdes2;
    int frame_len = (status >> RX_FRAME_LEN_SHIFT) & RX_FRAME_LEN_MASK;
    char *replacement = 0;

    // Only deliver a complete, error-free frame from this buffer.
    if ((status & (RX_FIRST | RX_LAST | RX_ERROR)) == (RX_FIRST | RX_LAST)
        && frame_len >= sizeof(struct eth) + ETH_FCS_SIZE
        && frame_len <= RX_BUFFER_SIZE)
      replacement = kalloc();

    // If allocation fails or the frame is invalid, reuse this buffer.
    if (replacement != 0)
      desc->rdes2 = (uint32)(uint64)replacement;

    __sync_synchronize();
    desc->rdes0 = DESC_OWN;
    rx_next = (rx_next + 1) % RX_RING_SIZE;

    if (replacement != 0)
      net_rx(buf, frame_len - ETH_FCS_SIZE);
  }
}

// Acknowledge the interrupt, reclaim TX buffers, and drain RX.
void
tulip_intr(void)
{
  uint32 status;

  do {
    acquire(&tx_lock);
    status = *(volatile uint32 *)&tulip_csrs[CSR_STATUS];
    tulip_write_csr(CSR_STATUS, status);
    for (int slot = 0; slot < TX_RING_SIZE; slot++)
      tulip_tx_reclaim(slot);
    release(&tx_lock);

    tulip_recv();
    __sync_synchronize();
    tulip_write_csr(CSR_RX_POLL, 1);

    // An RX or TX event can arrive while acknowledging the previous one.
    // Drain any remaining events before completing the interrupt at the PLIC.
    status = *(volatile uint32 *)&tulip_csrs[CSR_STATUS];
  } while (status & (CSR5_RI | CSR5_TI));
}

