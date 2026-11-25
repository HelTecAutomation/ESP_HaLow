/*
 * NAPT: HaLow mesh point uplink -> Ethernet (W5500) downstream.
 *
 * Topology:
 *
 *   HaLow mesh gateway
 *          ^
 *          | mesh point
 *       ESP32-S3
 *          | W5500 Ethernet + DHCP server
 *          v
 *      Ethernet LAN clients
 *
 * W5500 pin assignment:
 *   RST  = 10
 *   INT  = 11
 *   CS   = 12
 *   CLK  = 13
 *   MISO = 14
 *   MOSI = 15
 *
 * The W5500 uses HSPI/SPI3, while HaLow uses SPI2.
 */
#include <HaLow.h>
#include <ETH.h>
#include <SPI.h>

#include <Arduino.h>
#include <esp_netif.h>
#include <esp_netif_net_stack.h>
#include <lwip/netif.h>
#include "lwip/tcpip.h"
#include <lwip/ip_addr.h>
#include <lwip/err.h>
#include <lwip/udp.h>
#include <dhcpserver/dhcpserver.h>
#include <dhcpserver/dhcpserver_options.h>
#include "mmwlan.h"
#include "mmipal.h"

/* ------------------------ Configuration options ------------------------ */

#define HALOW_REGION       "US"
#define MESH_ID            "HaLow-Mesh"
#define MESH_PASSWORD      "heltec.org"
#define MESH_CHANNEL       28
#define MESH_BANDWIDTH     8

#ifndef MESH_PEER_WHITELIST_ENABLE
#define MESH_PEER_WHITELIST_ENABLE 0
#endif
#ifndef MESH_PEER_WHITELIST_0
#define MESH_PEER_WHITELIST_0 ""
#endif
#ifndef MESH_PEER_WHITELIST_1
#define MESH_PEER_WHITELIST_1 ""
#endif
#ifndef MESH_PEER_WHITELIST_2
#define MESH_PEER_WHITELIST_2 ""
#endif
#ifndef MESH_PEER_WHITELIST_3
#define MESH_PEER_WHITELIST_3 ""
#endif

/*
 * Mesh point IP mode:
 *   1 = DHCP client
 *   0 = static IP
 */
#ifndef HALOW_USE_DHCP
#define HALOW_USE_DHCP 1
#endif

#if !HALOW_USE_DHCP
IPAddress mesh_local_IP(192, 168, 1, 10);
IPAddress mesh_gateway(192, 168, 1, 1);
IPAddress mesh_subnet(255, 255, 255, 0);
IPAddress mesh_primaryDNS(8, 8, 8, 8);
IPAddress mesh_secondaryDNS(8, 8, 4, 4);
#endif

/* Ethernet downstream configuration. */
IPAddress eth_local_IP(192, 168, 4, 1);
IPAddress eth_gateway(192, 168, 4, 1);
IPAddress eth_subnet(255, 255, 255, 0);
IPAddress eth_primaryDNS(8, 8, 8, 8);
IPAddress eth_secondaryDNS(8, 8, 4, 4);

IPAddress eth_lease_start(192, 168, 4, 100);
IPAddress eth_lease_end(192, 168, 4, 150);

/* W5500 SPI Ethernet pin assignment. */
#define ETH_PHY_ADDR   1
#define ETH_PHY_CS     12
#define ETH_PHY_IRQ    11
#define ETH_PHY_RST    10
#define ETH_SPI_SCK    13
#define ETH_SPI_MISO   14
#define ETH_SPI_MOSI   15

SPIClass ethSPI(HSPI);

#ifndef ENABLE_ETH_DHCP_SERVER
#define ENABLE_ETH_DHCP_SERVER 1
#endif
#ifndef ENABLE_NAPT
#define ENABLE_NAPT 1
#endif

/* ------------------------ End of configuration options ------------------------ */

static dhcps_t *eth_dhcp_server = NULL;
static struct netif *eth_dhcp_netif = NULL;
static uint32_t eth_dhcp_bound_ip = 0;
static bool eth_dhcp_running = false;

static void eth_dhcp_lease_cb(void *arg, uint8_t ip[4], uint8_t mac[6])
{
  (void)arg;
  Serial.printf("DHCP lease: %u.%u.%u.%u -> %02X:%02X:%02X:%02X:%02X:%02X\r\n",
                ip[0], ip[1], ip[2], ip[3],
                mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
}

static void stop_eth_dhcp_lwip(void)
{
  if (eth_dhcp_server == NULL || !eth_dhcp_running || eth_dhcp_netif == NULL)
  {
    return;
  }

  if (dhcps_stop(eth_dhcp_server, eth_dhcp_netif) == ERR_OK)
  {
    eth_dhcp_running = false;
    eth_dhcp_bound_ip = 0;
    Serial.println("Ethernet DHCP server stopped");
  }
}

/*
 * dhcps_start() only binds the UDP PCB to an address, not to a netif.
 * Bind it to the ETH netif here so DHCP broadcasts that arrive on the HaLow
 * netif are not handled by this server. This mirrors esp-iot-bridge's
 * dhcpserver.patch (udp_bind_netif) without having to rebuild ESP-IDF.
 */
static void bind_eth_dhcp_pcb_to_netif(struct netif *eth_netif)
{
  for (struct udp_pcb *pcb = udp_pcbs; pcb != NULL; pcb = pcb->next)
  {
    if (pcb->local_port == 67)
    {
      udp_bind_netif(pcb, eth_netif);
      return;
    }
  }
}

static bool start_eth_dhcp_lwip(void)
{
  struct netif *eth_netif = (struct netif *)esp_netif_get_netif_impl(ETH.netif());
  if (eth_netif == NULL)
  {
    Serial.println("Ethernet netif not available");
    return false;
  }

  /* Do not bind to 0.0.0.0: on link down esp_netif_down() clears the netif
   * address, and lwIP never re-syncs a UDP PCB across an ANY transition. */
  esp_netif_ip_info_t ip_info;
  if (esp_netif_get_ip_info(ETH.netif(), &ip_info) != ESP_OK || ip_info.ip.addr == 0)
  {
    Serial.println("Ethernet netif has no IP; DHCP server not started");
    return false;
  }

  /* Like esp-iot-bridge, keep the DHCP server running across link up/down.
   * esp_netif_up() restores the same static address, so the existing PCB
   * binding stays valid and the lease pool can be reused after a cable cycle.
   * Only (re)start when it is not running or when the address/netif changed. */
  if (eth_dhcp_running && eth_dhcp_netif == eth_netif && eth_dhcp_bound_ip == ip_info.ip.addr)
  {
    bind_eth_dhcp_pcb_to_netif(eth_netif);
    return true;
  }

  stop_eth_dhcp_lwip();

  if (eth_dhcp_server == NULL)
  {
    eth_dhcp_server = dhcps_new();
    if (eth_dhcp_server == NULL)
    {
      Serial.println("dhcps_new failed");
      return false;
    }
  }

  dhcps_t *server = eth_dhcp_server;

  dhcps_lease_t lease;
  lease.enable = true;
  lease.start_ip.addr = (uint32_t)eth_lease_start;
  lease.end_ip.addr = (uint32_t)eth_lease_end;
  dhcps_set_option_info(server, REQUESTED_IP_ADDRESS, &lease, sizeof(lease));

  ip4_addr_t netmask;
  netmask.addr = (uint32_t)eth_subnet;
  dhcps_set_option_info(server, SUBNET_MASK, &netmask, sizeof(netmask));

  ip_addr_t dns;
  eth_primaryDNS.to_ip_addr_t(&dns);
  dhcps_offer_t offer_dns = OFFER_DNS;
  dhcps_set_option_info(server, DOMAIN_NAME_SERVER, &offer_dns, sizeof(offer_dns));
  dhcps_dns_setserver(server, &dns);

  ip4_addr_t server_ip;
  server_ip.addr = (uint32_t)eth_local_IP;

  dhcps_set_new_lease_cb(server, eth_dhcp_lease_cb, NULL);

  if (dhcps_start(server, eth_netif, server_ip) != ERR_OK)
  {
    Serial.println("dhcps_start failed");
    dhcps_delete(server);
    eth_dhcp_server = NULL;
    eth_dhcp_netif = NULL;
    return false;
  }

  eth_dhcp_netif = eth_netif;
  eth_dhcp_bound_ip = ip_info.ip.addr;
  eth_dhcp_running = true;
  bind_eth_dhcp_pcb_to_netif(eth_netif);
  Serial.printf("Ethernet DHCP server: %s - %s\r\n",
                eth_lease_start.toString().c_str(),
                eth_lease_end.toString().c_str());
  return true;
}

static bool eth_configured = false;

static void enable_napt_cb(void *arg)
{
  (void)arg;

  if (!eth_configured)
  {
    return;
  }

#if ENABLE_ETH_DHCP_SERVER
  if (!start_eth_dhcp_lwip())
  {
    Serial.println("Ethernet DHCP server not started (netif not ready)");
    return;
  }
#endif

#if ENABLE_NAPT
  /* Keep NAPT enabled across link up/down. It is bound to the ETH netif and
   * only forwards when that netif is up with a valid address, so there is no
   * need (and it is unsafe) to toggle it from the disconnect callback. */
  netif_set_default(HaLow.netif());
  ip_napt_enable((uint32_t)eth_local_IP, 1);
  Serial.println("NAPT enabled: mesh point -> Ethernet");
#endif
}

static void onEthEvent(arduino_event_id_t event, arduino_event_info_t info)
{
  (void)info;

  switch (event)
  {
  case ARDUINO_EVENT_ETH_START:
    Serial.println("ETH started");
    break;

  case ARDUINO_EVENT_ETH_CONNECTED:
    Serial.println("ETH link connected");
    if (tcpip_callback(enable_napt_cb, NULL) != ERR_OK)
    {
      Serial.println("Failed to schedule NAPT enable");
    }
    break;

  case ARDUINO_EVENT_ETH_DISCONNECTED:
  case ARDUINO_EVENT_ETH_STOP:
    /* Keep DHCP server and NAPT running; esp_netif restores the static IP on
     * reconnect, so the existing binding stays valid. */
    Serial.println("ETH link down (DHCP/NAPT kept running)");
    break;

  default:
    break;
  }
}

static bool configure_mesh_whitelist(void)
{
#if MESH_PEER_WHITELIST_ENABLE
    static const char *const configured[] = {
        MESH_PEER_WHITELIST_0,
        MESH_PEER_WHITELIST_1,
        MESH_PEER_WHITELIST_2,
        MESH_PEER_WHITELIST_3,
    };
    uint8_t peers[MMWLAN_MESH_PEER_WHITELIST_MAX][MMWLAN_MAC_ADDR_LEN];
    size_t peer_count = 0;

    for (size_t i = 0; i < MMWLAN_MESH_PEER_WHITELIST_MAX; i++)
    {
        if (configured[i][0] == '\0')
        {
            continue;
        }

        unsigned value[MMWLAN_MAC_ADDR_LEN];
        if (sscanf(configured[i], "%x:%x:%x:%x:%x:%x",
                   &value[0], &value[1], &value[2],
                   &value[3], &value[4], &value[5]) != MMWLAN_MAC_ADDR_LEN)
        {
            Serial.printf("[MESH ACL] invalid whitelist MAC: %s\r\n", configured[i]);
            return false;
        }

        bool all_zero = true;
        for (size_t j = 0; j < MMWLAN_MAC_ADDR_LEN; j++)
        {
            if (value[j] > 0xFF)
            {
                Serial.printf("[MESH ACL] invalid whitelist MAC: %s\r\n", configured[i]);
                return false;
            }
            peers[peer_count][j] = (uint8_t)value[j];
            if (peers[peer_count][j] != 0)
            {
                all_zero = false;
            }
        }
        if (all_zero || (peers[peer_count][0] & 0x01))
        {
            Serial.printf("[MESH ACL] invalid whitelist MAC: %s\r\n", configured[i]);
            return false;
        }
        peer_count++;
    }

    if (peer_count == 0)
    {
        Serial.println("[MESH ACL] whitelist enabled but no MAC configured");
        return false;
    }

    if (!HaLow.meshSetPeerWhitelist(
            (const uint8_t (*)[MMWLAN_MAC_ADDR_LEN])peers, peer_count))
    {
        Serial.println("[MESH ACL] failed to set whitelist");
        return false;
    }

    Serial.printf("[MESH ACL] whitelist=%u peer(s)\r\n", (unsigned)peer_count);
    for (size_t i = 0; i < peer_count; i++)
    {
        Serial.printf("  %02X:%02X:%02X:%02X:%02X:%02X\r\n",
                      peers[i][0], peers[i][1], peers[i][2],
                      peers[i][3], peers[i][4], peers[i][5]);
    }
#endif
    return true;
}

void setup()
{
  Serial.begin(115200);
  delay(100);

  Serial.printf("\r\nMesh point IP mode: %s\r\n",
                HALOW_USE_DHCP ? "DHCP" : "static");

#ifdef HT_RC3268
  pinMode(HALOW_LDO_CTRL, OUTPUT);
  digitalWrite(HALOW_LDO_CTRL, HALOW_LDO_ENABLE);
#endif

#if !HALOW_USE_DHCP
  if (!HaLow.config(mesh_local_IP, mesh_gateway, mesh_subnet,
                    mesh_primaryDNS, mesh_secondaryDNS))
  {
    Serial.println("Mesh point static IP configuration failed");
  }
#endif

  if (!configure_mesh_whitelist())
  {
    Serial.println("Mesh whitelist configuration failed");
    return;
  }

  if (!HaLow.meshBegin(MESH_ID, MESH_PASSWORD, MESH_CHANNEL,
                       MESH_BANDWIDTH, HALOW_REGION))
  {
    Serial.println("Failed to start mesh point");
    return;
  }

  while (HaLow.status() != WL_CONNECTED)
  {
    delay(500);
    Serial.print(".");
  }

  Serial.println();
  Serial.println("Mesh point connected");
  Serial.print("Mesh IP: ");
  Serial.println(HaLow.localIP());
  Serial.print("Mesh gateway: ");
  Serial.println(HaLow.gatewayIP());

  /* Configure W5500 as a static downstream Ethernet interface. */
  Network.onEvent(onEthEvent);

  ethSPI.begin(ETH_SPI_SCK, ETH_SPI_MISO, ETH_SPI_MOSI);

  if (!ETH.begin(ETH_PHY_W5500, ETH_PHY_ADDR, ETH_PHY_CS,
                 ETH_PHY_IRQ, ETH_PHY_RST, ethSPI, 20))
  {
    Serial.println("W5500 Ethernet init failed");
    return;
  }

  delay(50);

  if (!ETH.config(eth_local_IP, eth_gateway, eth_subnet,
                  eth_primaryDNS, eth_secondaryDNS))
  {
    Serial.println("Ethernet static IP configuration failed");
  }
  else
  {
    eth_configured = true;

    Serial.print("ETH IP: ");
    Serial.println(ETH.localIP());

  }

  if (ETH.linkUp())
  {
    if (tcpip_callback(enable_napt_cb, NULL) != ERR_OK)
    {
      Serial.println("Failed to schedule NAPT enable");
    }
  }
  else
  {
    Serial.println("ETH link is down; NAPT/DHCP will start when link is up");
  }
}

static void printMeshStatus()
{
  struct mmwlan_mesh_link_stats links[MMWLAN_MESH_LINK_STATS_MAX];
  size_t count = HaLow.meshGetLinkStats(links, MMWLAN_MESH_LINK_STATS_MAX);

  Serial.printf("[MESH] IP=%s MAC=%s RSSI=%d peers=%u\r\n",
                HaLow.localIP().toString().c_str(),
                HaLow.macAddress().c_str(),
                HaLow.RSSI(),
                (unsigned)count);

  for (size_t i = 0; i < count; i++)
  {
    const struct mmwlan_mesh_link_stats *link = &links[i];
    bool zero = true;
    for (size_t j = 0; j < 6; j++)
    {
      if (link->peer[j] != 0)
      {
        zero = false;
        break;
      }
    }
    if (zero)
    {
      continue;
    }

    Serial.printf("  peer=%02X:%02X:%02X:%02X:%02X:%02X rssi_avg=%d min=%d max=%d rx=%lu tx_ok=%lu tx_fail=%lu\r\n",
                  link->peer[0], link->peer[1], link->peer[2],
                  link->peer[3], link->peer[4], link->peer[5],
                  link->rssi_avg, link->rssi_min, link->rssi_max,
                  (unsigned long)link->rx_frames,
                  (unsigned long)link->tx_ok,
                  (unsigned long)link->tx_fail);
  }
}

void loop()
{
  static uint32_t last_report = 0;
  uint32_t now = millis();

  if (now - last_report >= 5000)
  {
    last_report = now;
    printMeshStatus();
    Serial.printf("[%u][NAPT] Mesh=%s ETH=%s\r\n",millis(),
                  HaLow.localIP().toString().c_str(),
                  ETH.localIP().toString().c_str());
  }

  delay(100);
}
