#include <time.h>
#define _POSIX_C_SOURCE 200809L
#include <arpa/inet.h>
#include <errno.h>
#include <linux/if_ether.h>
#include <linux/if_link.h>
#include <linux/if_xdp.h>
#include <net/if.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>
#include <xdp/xsk.h>

#define NUM_FRAMES 64
#define FRAME_SIZE 2048
#define ETH_P_CUSTOM_L2 0x88b5

struct rx_args {
  const char *ifname;
  uint8_t expected_dst_mac[ETH_ALEN];
};

struct tx_args {
  const char *ifname;
  uint8_t dst_mac[ETH_ALEN];
  uint8_t src_mac[ETH_ALEN];
};

static int read_mac_sysfs(const char *ifname, uint8_t mac[ETH_ALEN]) {
  char path[128];
  snprintf(path, sizeof(path), "/sys/class/net/%s/address", ifname);

  FILE *f = fopen(path, "r");
  if (!f) {
    perror("fopen mac sysfs");
    return -1;
  }

  unsigned int b[ETH_ALEN];
  int n = fscanf(f, "%02x:%02x:%02x:%02x:%02x:%02x", &b[0], &b[1], &b[2], &b[3],
                 &b[4], &b[5]);
  fclose(f);

  if (n != ETH_ALEN) {
    fprintf(stderr, "Failed to parse MAC for %s\n", ifname);
    return -1;
  }

  printf("Mac: ");
  for (int i = 0; i < ETH_ALEN; i++) {
    mac[i] = (uint8_t)b[i];
    printf("%x::", mac[i]);
  }
  printf("\n");

  return 0;
}

static void *rx_thread_fn(void *arg) {
  struct rx_args *rx_cfg = (struct rx_args *)arg;

  void *umem_buf = NULL;

  size_t page_size = sysconf(_SC_PAGESIZE);
  if (posix_memalign(&umem_buf, page_size, NUM_FRAMES * FRAME_SIZE) != 0) {
    perror("posix_memalign rx");
    return NULL;
  }

  printf("Got umem buf aligned with page size %zu\n", page_size);

  struct xsk_umem *umem = NULL;
  struct xsk_ring_prod fq;
  struct xsk_ring_cons cq;
  if (xsk_umem__create(&umem, umem_buf, NUM_FRAMES * FRAME_SIZE, &fq, &cq,
                       NULL) != 0) {
    perror("xsk_umem__create rx");
    free(umem_buf);
    return NULL;
  }

  printf("Created umem buffers\n");

  /* Populate Fill Ring so the kernel has UMEM chunks for incoming packets */
  uint32_t fq_idx = 0;
  uint32_t reserved = xsk_ring_prod__reserve(&fq, NUM_FRAMES, &fq_idx);
  for (uint32_t i = 0; i < reserved; i++) {
    *xsk_ring_prod__fill_addr(&fq, fq_idx + i) = (uint64_t)(i * FRAME_SIZE);
  }
  xsk_ring_prod__submit(&fq, reserved);

  struct xsk_socket *xsk = NULL;
  struct xsk_ring_cons rx;
  struct xsk_ring_prod tx;
  struct xsk_socket_config cfg = {
      .rx_size = XSK_RING_CONS__DEFAULT_NUM_DESCS,
      .tx_size = XSK_RING_PROD__DEFAULT_NUM_DESCS,
      // .libxdp_flags = XSK_LIBXDP_FLAGS__INHIBIT_PROG_LOAD,
      .libxdp_flags = 0,
      .xdp_flags = XDP_FLAGS_SKB_MODE,
      .bind_flags = XDP_COPY,
  };

  if (xsk_socket__create(&xsk, rx_cfg->ifname, 0, umem, &rx, &tx, &cfg) != 0) {
    perror("xsk_socket__create rx");
    xsk_umem__delete(umem);
    free(umem_buf);
    return NULL;
  }

  printf("Created xsk socket\n");

  struct timespec req = {0};
  req.tv_sec = 1;

  printf("[RX:%s] Listening for custom Ethernet frames...\n", rx_cfg->ifname);

  bool received = false;
  for (int attempts = 0; attempts < 500 && !received; attempts++) {
    uint32_t rx_idx = 0;
    unsigned int n_rx = xsk_ring_cons__peek(&rx, 8, &rx_idx);
    if (n_rx == 0) {
      printf("Got n_rx %d, now sleeping\n", n_rx);
      nanosleep(&req, NULL);
      continue;
    }

    uint32_t fq_reclaim_idx = 0;
    (void)xsk_ring_prod__reserve(&fq, n_rx, &fq_reclaim_idx);

    for (unsigned int i = 0; i < n_rx; i++) {
      const struct xdp_desc *desc = xsk_ring_cons__rx_desc(&rx, rx_idx + i);
      const uint8_t *pkt = (const uint8_t *)umem_buf + desc->addr;

      if (desc->len >= sizeof(struct ethhdr)) {
        const struct ethhdr *eth = (const struct ethhdr *)pkt;
        uint16_t proto = ntohs(eth->h_proto);

        if (proto == ETH_P_CUSTOM_L2 &&
            memcmp(eth->h_dest, rx_cfg->expected_dst_mac, ETH_ALEN) == 0) {
          size_t payload_len = desc->len - sizeof(struct ethhdr);
          const char *payload = (const char *)(pkt + sizeof(struct ethhdr));
          printf("[RX:%s] Received %u bytes (ethertype=0x%04x, "
                 "payload=\"%.*s\")\n",
                 rx_cfg->ifname, desc->len, proto, (int)payload_len, payload);
          received = true;
        }
      }

      /* Return UMEM frame to Fill Ring */
      *xsk_ring_prod__fill_addr(&fq, fq_reclaim_idx + i) = desc->addr;
    }

    xsk_ring_prod__submit(&fq, n_rx);
    xsk_ring_cons__release(&rx, n_rx);
  }

  if (!received) {
    fprintf(stderr, "[RX:%s] Timed out waiting for frame\n", rx_cfg->ifname);
  }

  xsk_socket__delete(xsk);
  xsk_umem__delete(umem);
  free(umem_buf);
  return NULL;
}

static void *tx_thread_fn(void *arg) {
  struct tx_args *tx_cfg = (struct tx_args *)arg;
  usleep(50000); /* Brief pause so RX socket finishes binding */

  void *umem_buf = NULL;
  if (posix_memalign(&umem_buf, getpagesize(), NUM_FRAMES * FRAME_SIZE) != 0) {
    perror("posix_memalign tx");
    return NULL;
  }

  struct xsk_umem *umem = NULL;
  struct xsk_ring_prod fq;
  struct xsk_ring_cons cq;
  if (xsk_umem__create(&umem, umem_buf, NUM_FRAMES * FRAME_SIZE, &fq, &cq,
                       NULL) != 0) {
    perror("xsk_umem__create tx");
    free(umem_buf);
    return NULL;
  }

  struct xsk_socket *xsk = NULL;
  struct xsk_ring_cons rx;
  struct xsk_ring_prod tx;
  struct xsk_socket_config cfg = {
      .rx_size = XSK_RING_CONS__DEFAULT_NUM_DESCS,
      .tx_size = XSK_RING_PROD__DEFAULT_NUM_DESCS,
      .libxdp_flags = XSK_LIBXDP_FLAGS__INHIBIT_PROG_LOAD,
      .xdp_flags = XDP_FLAGS_SKB_MODE,
      .bind_flags = XDP_COPY,
  };

  if (xsk_socket__create(&xsk, tx_cfg->ifname, 0, umem, &rx, &tx, &cfg) != 0) {
    perror("xsk_socket__create tx");
    xsk_umem__delete(umem);
    free(umem_buf);
    return NULL;
  }

  const char msg[] = "veth0 -> veth1 via AF_XDP";
  uint64_t addr = 0;
  uint8_t *frame = (uint8_t *)umem_buf + addr;

  struct ethhdr *eth = (struct ethhdr *)frame;
  memcpy(eth->h_dest, tx_cfg->dst_mac, ETH_ALEN);
  memcpy(eth->h_source, tx_cfg->src_mac, ETH_ALEN);
  eth->h_proto = htons(ETH_P_CUSTOM_L2);

  memcpy(frame + sizeof(*eth), msg, sizeof(msg) - 1);
  uint32_t pkt_len = (uint32_t)(sizeof(*eth) + sizeof(msg) - 1);

  uint32_t tx_idx = 0;
  if (xsk_ring_prod__reserve(&tx, 1, &tx_idx) == 1) {
    struct xdp_desc *desc = xsk_ring_prod__tx_desc(&tx, tx_idx);
    desc->addr = addr;
    desc->len = pkt_len;
    desc->options = 0;
    xsk_ring_prod__submit(&tx, 1);
  }

  if (sendto(xsk_socket__fd(xsk), NULL, 0, MSG_DONTWAIT, NULL, 0) < 0 &&
      errno != EAGAIN && errno != EWOULDBLOCK) {
    perror("sendto tx kick");
  }
  printf("[TX:%s] Sent %u-byte custom Ethernet frame\n", tx_cfg->ifname,
         pkt_len);

  uint32_t cq_idx = 0;
  while (xsk_ring_cons__peek(&cq, 1, &cq_idx) == 0) {
    usleep(1000);
  }
  xsk_ring_cons__release(&cq, 1);

  xsk_socket__delete(xsk);
  xsk_umem__delete(umem);
  free(umem_buf);
  return NULL;
}

int main(void) {
  struct rx_args rx_cfg = {.ifname = "veth1"};
  struct tx_args tx_cfg = {.ifname = "veth0"};

  if (read_mac_sysfs("veth1", rx_cfg.expected_dst_mac) != 0)
    return 1;
  memcpy(tx_cfg.dst_mac, rx_cfg.expected_dst_mac, ETH_ALEN);
  if (read_mac_sysfs("veth0", tx_cfg.src_mac) != 0)
    return 1;

  pthread_t rx_tid, tx_tid;
  if (pthread_create(&rx_tid, NULL, rx_thread_fn, &rx_cfg) != 0) {
    perror("pthread_create rx");
    return 1;
  }
  if (pthread_create(&tx_tid, NULL, tx_thread_fn, &tx_cfg) != 0) {
    perror("pthread_create tx");
    return 1;
  }

  pthread_join(tx_tid, NULL);
  pthread_join(rx_tid, NULL);
  return 0;
}
