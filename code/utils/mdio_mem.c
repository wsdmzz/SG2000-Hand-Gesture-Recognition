/*
 * mdio_mem.c — 绕过驱动 ioctl（CV182X 的 stmmac 没实现 SIOCGMIIREG，返回 errno 65），
 * 直接用 /dev/mem 操作 GMAC 的 MDIO 寄存器读/写内部 ePHY。
 *
 * 依据（b_plan/01_sdk/sophpi/linux_5.10/drivers/net/ethernet/stmicro/stmmac/）：
 *   dwmac1000.h  : GMAC_MII_ADDR=0x10, GMAC_MII_DATA=0x14, BUSY=0x1, WRITE=0x2
 *   dwmac1000_core.c: addr_shift=11 (phyaddr), reg_shift=6 (regaddr), clk_csr_shift=2
 *   stmmac_mdio.c: 读=先写 data=0，再写 addr(BUSY|phy<<11|reg<<6|csr<<2)，轮询 BUSY 清零；
 *                  写=多置 WRITE 位（bit1）
 * GMAC 基址 0x04070000（dmesg: bm-dwmac 4070000.ethernet）。
 *
 * 注意：内核 phy 状态机每秒也会读一次 MDIO，偶发争用可能导致单次读取失败（重试即可）。
 *
 * 用法：
 *   mdio_mem                 # 读关键寄存器并解码（BMSR 链接位、ANLPAR 对端能力）
 *   mdio_mem r REG           # 读单个寄存器
 *   mdio_mem w REG VAL       # 写单个寄存器（谨慎：会改变 PHY 状态）
 *   mdio_mem force-full      # 强制 100M 全双工、关自协商（BMCR=0x2100）
 *   mdio_mem restart-aneg    # 重启自协商（BMCR 置 ANENABLE|ANRESTART，保留速度位）
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include <sys/mman.h>

#define GMAC_BASE 0x04070000UL
#define MII_ADDR_OFF 0x10
#define MII_DATA_OFF 0x14
#define MII_BUSY 0x1
#define MII_WRITE 0x2
#define PHY_ADDR 0

static volatile uint32_t *g_map;
static uint32_t g_csr; /* MDC 分频档：从 MII_ADDR 现读（内核最后一次事务留的值），实测本板=5 */

static int mdio_wait(int max_us) {
  for (int i = 0; i < max_us; i++) {
    if (!(g_map[MII_ADDR_OFF / 4] & MII_BUSY)) return 0;
    usleep(1);
  }
  return -1;
}

static int mdio_read(int reg, uint32_t *out) {
  if (mdio_wait(10000)) return -1;
  g_map[MII_DATA_OFF / 4] = 0;
  g_map[MII_ADDR_OFF / 4] =
      MII_BUSY | (g_csr << 2) | ((uint32_t)PHY_ADDR << 11) | ((uint32_t)reg << 6);
  if (mdio_wait(10000)) return -1;
  *out = g_map[MII_DATA_OFF / 4] & 0xffff;
  return 0;
}

static int mdio_write(int reg, uint32_t val) {
  if (mdio_wait(10000)) return -1;
  g_map[MII_DATA_OFF / 4] = val & 0xffff;
  g_map[MII_ADDR_OFF / 4] = MII_BUSY | MII_WRITE | (g_csr << 2) |
                            ((uint32_t)PHY_ADDR << 11) | ((uint32_t)reg << 6);
  return mdio_wait(10000);
}

static uint32_t rd_or_err(const char *tag, int reg) {
  uint32_t v = 0;
  int rc = mdio_read(reg, &v);
  if (rc) { printf("%-14s reg%-2d 读失败(rc=%d, addr=%#x)\n", tag, reg, rc, g_map[MII_ADDR_OFF / 4]); return 0; }
  printf("%-14s reg%-2d = %#06x\n", tag, reg, v);
  return v;
}

int main(int argc, char **argv) {
  int fd = open("/dev/mem", O_RDWR | O_SYNC);
  if (fd < 0) { perror("/dev/mem"); return 1; }
  void *p = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, GMAC_BASE);
  if (p == MAP_FAILED) { perror("mmap"); return 1; }
  g_map = (volatile uint32_t *)p;
  /* MDC 分频必须跟内核一致，否则事务静默出错（实测本板 MII_ADDR 里是 5） */
  g_csr = (g_map[MII_ADDR_OFF / 4] >> 2) & 0xf;
  if (!g_csr) g_csr = 5;

  if (argc >= 3 && !strcmp(argv[1], "r")) {
    uint32_t v = rd_or_err("", (int)strtol(argv[2], NULL, 0));
    (void)v;
    return 0;
  }
  if (argc >= 4 && !strcmp(argv[1], "w")) {
    int reg = (int)strtol(argv[2], NULL, 0);
    uint32_t val = (uint32_t)strtol(argv[3], NULL, 0);
    if (mdio_write(reg, val)) { printf("写 reg%d 失败\n", reg); return 1; }
    uint32_t back = 0;
    mdio_read(reg, &back);
    printf("写 reg%d=%#x 读回=%#x %s\n", reg, val, back, back == (val & 0xffff) ? "一致" : "不一致");
    return 0;
  }
  if (argc >= 2 && !strcmp(argv[1], "force-full")) {
    /* BMCR: 0x2000=SPEED100, 0x0100=FULLDPLX, 0x1000=ANENABLE 清掉 → 0x2100 */
    if (mdio_write(0, 0x2100)) { printf("写 BMCR 失败\n"); return 1; }
    uint32_t bmcr = 0, bmsr = 0;
    mdio_read(0, &bmcr); mdio_read(1, &bmsr);
    printf("BMCR=%#06x BMSR=%#06x link=%d\n", bmcr, bmsr, !!(bmsr & 4));
    return 0;
  }
  if (argc >= 2 && !strcmp(argv[1], "restart-aneg")) {
    uint32_t bmcr = 0;
    mdio_read(0, &bmcr);
    uint32_t v = (bmcr | 0x1200) & ~0x2000 & ~0x0100; /* ANENABLE|ANRESTART, 清 force 速度位 */
    if (mdio_write(0, v)) { printf("写 BMCR 失败\n"); return 1; }
    printf("BMCR %#06x -> %#06x（重启自协商）\n", bmcr, v);
    return 0;
  }

  /* 默认：读关键寄存器 */
  printf("== GMAC@%#lx MDIO (phy=%d) ==\n", (unsigned long)GMAC_BASE, PHY_ADDR);
  uint32_t bmcr = rd_or_err("BMCR", 0);
  uint32_t bmsr = rd_or_err("BMSR", 1);
  uint32_t id1 = rd_or_err("PHY_ID1", 2);
  uint32_t id2 = rd_or_err("PHY_ID2", 3);
  uint32_t anar = rd_or_err("ANAR", 4);
  uint32_t anlp = rd_or_err("ANLPAR", 5);
  uint32_t gsr = rd_or_err("1000BASE-T", 9);

  printf("=== 判读 ===\n");
  printf("PHY_ID=%#04x:%#04x %s\n", id1, id2,
         (id1 == 0x0043 && id2 == 0x5649) ? "(CV182XA 正常应答)" : "(非常规值)");
  printf("BMCR: aneg=%d restart=%d pdown=%d isolate=%d speed100=%d fulldup=%d\n",
         !!(bmcr & 0x1000), !!(bmcr & 0x0200), !!(bmcr & 0x0800), !!(bmcr & 0x0400),
         !!(bmcr & 0x2000), !!(bmcr & 0x0100));
  printf("BMSR: link=%d aneg_complete=%d aneg_cap=%d remote_fault=%d\n",
         !!(bmsr & 0x0004), !!(bmsr & 0x0020), !!(bmsr & 0x0008), !!(bmsr & 0x0010));
  printf("ANAR(local)=%#06x ANLPAR(partner)=%#06x GSR=%#06x\n", anar, anlp, gsr);
  if (bmsr & 0x0004) printf("  ⇒ PHY 看到链路 up\n");
  else if (anlp == 0) printf("  ⇒ 没链路且对端能力=0：PHY 没收到对端 FLP（线/口/对端）\n");
  else printf("  ⇒ 没链路但对端能力非 0：收到过 FLP，协商未完成（多半速度/双工或随机化重协商失败，见 cvitek.c read_status）\n");
  munmap(p, 4096);
  close(fd);
  return 0;
}
