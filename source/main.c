#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

#include <switch.h>

/* ------------------------------------------------------------------------- */
/* Target adapter & protocol constants                                       */
/* ------------------------------------------------------------------------- */

#define TARGET_VID 0x0BDA
#define TARGET_PID 0x8152

/* Standard USB requests */
#define USB_REQ_GET_CONFIGURATION 0x08
#define USB_REQ_SET_CONFIGURATION 0x09
#define USB_REQ_SET_INTERFACE     0x0B
#define USB_REQ_GET_DESCRIPTOR    0x06

/* CDC-ECM class request */
#define CDC_SET_ETHERNET_PACKET_FILTER 0x43
#define CDC_PACKET_FILTER_DEFAULT      0x000E /* directed | broadcast | all_multicast */

/* Realtek RTL8152B vendor-specific OCP register access (from Linux r8152.c) */
#define RTL8152_REQT_READ     0xC0
#define RTL8152_REQ_GET_REGS  0x05
#define MCU_TYPE_USB          0x0000
#define MCU_TYPE_PLA          0x0100
#define BYTE_EN_DWORD         0xFF
#define BYTE_EN_WORD          0x33

#define PLA_IDR               0xC000
#define PLA_RCR               0xC010
#define PLA_TCR0              0xE610
#define PLA_PHYSTATUS         0xE908

#define LOG_DIR               "sdmc:/switch/nx-realtek-probe"
#define MAX_INTERFACES        32

/* Page-aligned USB DMA/control buffers required by usb:hs */
static u8 g_ctrl_buf[0x1000] __attribute__((aligned(0x1000)));
static u8 g_tx_buf[0x1000]   __attribute__((aligned(0x1000)));
static u8 g_rx_buf[0x1000]   __attribute__((aligned(0x1000)));
static u8 g_int_buf[0x1000]  __attribute__((aligned(0x1000)));
static UsbHsInterface g_ifaces[MAX_INTERFACES];
static u8 g_adapter_mac[6] = {0x74, 0xA7, 0xEA, 0xC3, 0x12, 0x8C};

static FILE *g_log_ts     = NULL;
static FILE *g_log_latest = NULL;
static char g_log_path[128];

/* Summary flags */
typedef struct {
    bool found_adapter;
    bool acquired;
    bool cfg1_ocp_mac_ok;
    bool cfg1_ocp_phy_ok;
    bool cfg1_ep_in_ok;
    bool cfg1_ep_out_ok;
    bool cfg1_ep_int_ok;
    bool cfg2_set_cfg_ok;
    u8   cfg2_readback;
    bool cfg2_get_alt1_ok;
    bool cfg2_set_alt1_ok;
    bool cfg2_ep_in_ok;
    bool cfg2_ep_out_ok;
    bool cfg2_ep_int_ok;
    bool cfg2_filter_ok;
    bool cfg2_int_rx_ok;
    bool cfg2_bulk_rx_ok;
    bool cfg2_bus_updated;
} ProbeSummary;

/* ------------------------------------------------------------------------- */
/* Logging helpers                                                           */
/* ------------------------------------------------------------------------- */

static void log_open(void) {
    mkdir("sdmc:/switch", 0777);
    mkdir(LOG_DIR, 0777);

    time_t now = time(NULL);
    struct tm *tm_info = localtime(&now);
    if (tm_info != NULL) {
        snprintf(g_log_path, sizeof(g_log_path),
                 LOG_DIR "/probe_%04d%02d%02d_%02d%02d%02d.log",
                 tm_info->tm_year + 1900, tm_info->tm_mon + 1, tm_info->tm_mday,
                 tm_info->tm_hour, tm_info->tm_min, tm_info->tm_sec);
    } else {
        snprintf(g_log_path, sizeof(g_log_path), LOG_DIR "/probe_run.log");
    }

    g_log_ts = fopen(g_log_path, "w");
    g_log_latest = fopen(LOG_DIR "/latest.log", "w");
}

static void log_close(void) {
    if (g_log_ts) {
        fflush(g_log_ts);
        fclose(g_log_ts);
        g_log_ts = NULL;
    }
    if (g_log_latest) {
        fflush(g_log_latest);
        fclose(g_log_latest);
        g_log_latest = NULL;
    }
}

static void log_printf(const char *fmt, ...) {
    char line[1024];
    va_list args;
    va_start(args, fmt);
    vsnprintf(line, sizeof(line), fmt, args);
    va_end(args);

    printf("%s", line);
    consoleUpdate(NULL);

    if (g_log_ts) {
        fputs(line, g_log_ts);
        fflush(g_log_ts);
    }
    if (g_log_latest) {
        fputs(line, g_log_latest);
        fflush(g_log_latest);
    }
}

static void log_hex(const char *prefix, const u8 *data, u32 len) {
    log_printf("%s (%u bytes):", prefix, len);
    for (u32 i = 0; i < len; i++) {
        if ((i % 16) == 0) {
            log_printf("\n  %04X: ", i);
        }
        log_printf("%02X ", data[i]);
    }
    log_printf("\n");
}

static void print_header(void) {
    u32 hos = hosversionGet();
    log_printf("============================================================\n");
    log_printf("  NX-Realtek Probe v0.1.0  (RTL8152B %04X:%04X Diagnostic)\n", TARGET_VID, TARGET_PID);
    log_printf("  Horizon OS: %u.%u.%u\n", HOSVER_MAJOR(hos), HOSVER_MINOR(hos), HOSVER_MICRO(hos));
    log_printf("  Log file: %s\n", g_log_path);
    log_printf("============================================================\n");
}

/* ------------------------------------------------------------------------- */
/* USB helpers                                                               */
/* ------------------------------------------------------------------------- */

static Result ctrl_xfer(UsbHsClientIfSession *s, u8 bmRequestType, u8 bRequest,
                        u16 wValue, u16 wIndex, u16 wLength, u32 *out_xfer) {
    u32 transferred = 0;
    if (wLength > sizeof(g_ctrl_buf)) {
        wLength = sizeof(g_ctrl_buf);
    }
    if ((bmRequestType & 0x80) != 0) {
        memset(g_ctrl_buf, 0, sizeof(g_ctrl_buf));
    }
    Result rc = usbHsIfCtrlXfer(s, bmRequestType, bRequest, wValue, wIndex,
                                wLength, g_ctrl_buf, &transferred);
    if (out_xfer) {
        *out_xfer = transferred;
    }
    return rc;
}

static Result get_active_configuration(UsbHsClientIfSession *s, u8 *out_cfg) {
    u32 xfer = 0;
    Result rc = ctrl_xfer(s, 0x80, USB_REQ_GET_CONFIGURATION, 0, 0, 1, &xfer);
    if (R_SUCCEEDED(rc) && xfer >= 1 && out_cfg) {
        *out_cfg = g_ctrl_buf[0];
    }
    return rc;
}

static Result set_configuration(UsbHsClientIfSession *s, u8 cfg_val) {
    return ctrl_xfer(s, 0x00, USB_REQ_SET_CONFIGURATION, cfg_val, 0, 0, NULL);
}

static Result rtl8152_ocp_read(UsbHsClientIfSession *s, u16 addr, u16 mcu_type,
                               u8 byte_en, u16 len, u32 *out_xfer) {
    return ctrl_xfer(s, RTL8152_REQT_READ, RTL8152_REQ_GET_REGS,
                     addr, (u16)(mcu_type | byte_en), len, out_xfer);
}

static void parse_config_descriptor(const u8 *buf, u32 len, const char *label) {
    if (len < 9 || buf[1] != 0x02) {
        log_printf("  [%s] Invalid config descriptor (len=%u, type=0x%02X)\n",
                   label, len, len > 1 ? buf[1] : 0);
        return;
    }
    u16 total_len = (u16)(buf[2] | (buf[3] << 8));
    u8 num_ifs = buf[4];
    u8 cfg_val = buf[5];
    u8 max_pwr = buf[8];
    log_printf("  [%s] bConfigurationValue=%u bNumInterfaces=%u wTotalLength=%u MaxPower=%u mA\n",
               label, cfg_val, num_ifs, total_len, (unsigned)max_pwr * 2);

    u32 limit = total_len < len ? total_len : len;
    u32 pos = 0;
    while (pos + 2 <= limit) {
        u8 dlen = buf[pos];
        u8 dtype = buf[pos + 1];
        if (dlen < 2 || pos + dlen > limit) {
            break;
        }
        if (dtype == 0x04 && dlen >= 9) {
            log_printf("    IF %u alt %u: class=%02X/%02X/%02X eps=%u\n",
                       buf[pos + 2], buf[pos + 3], buf[pos + 5], buf[pos + 6],
                       buf[pos + 7], buf[pos + 4]);
        } else if (dtype == 0x24 && dlen >= 3) {
            if (buf[pos + 2] == 0x0F && dlen >= 13) {
                log_printf("    CDC Ethernet Func Desc: iMACAddress=%u wMaxSegmentSize=%u\n",
                           buf[pos + 3], (u16)(buf[pos + 8] | (buf[pos + 9] << 8)));
            } else {
                log_printf("    CS_INTERFACE subtype=0x%02X len=%u\n", buf[pos + 2], dlen);
            }
        } else if (dtype == 0x05 && dlen >= 7) {
            u16 wMaxPkt = (u16)(buf[pos + 4] | (buf[pos + 5] << 8));
            log_printf("    EP 0x%02X attr=0x%02X maxPkt=%u interval=%u\n",
                       buf[pos + 2], buf[pos + 3], wMaxPkt, buf[pos + 6]);
        }
        pos += dlen;
    }
}

static void log_string_desc(UsbHsClientIfSession *s, u8 idx, const char *label) {
    u32 xfer = 0;
    Result rc = ctrl_xfer(s, 0x80, USB_REQ_GET_DESCRIPTOR, (u16)(0x0300 | idx), 0x0409, 0xFF, &xfer);
    if (R_FAILED(rc) || xfer < 2 || g_ctrl_buf[1] != 0x03) {
        log_printf("  String[%u] (%s): FAILED rc=0x%08X xfer=%u\n", idx, label, rc, xfer);
        return;
    }
    char ascii[128];
    u32 out = 0;
    for (u32 i = 2; i + 1 < xfer && out < sizeof(ascii) - 1; i += 2) {
        u8 ch = g_ctrl_buf[i];
        u8 hi = g_ctrl_buf[i + 1];
        ascii[out++] = (hi == 0 && ch >= 32 && ch < 127) ? (char)ch : '?';
    }
    ascii[out] = '\0';
    log_printf("  String[%u] (%s): \"%s\" (xfer=%u)\n", idx, label, ascii, xfer);
}

static bool test_open_ep(UsbHsClientIfSession *s, struct usb_endpoint_descriptor *desc,
                         const char *label, UsbHsClientEpSession *out_ep, bool keep_open) {
    UsbHsClientEpSession tmp_ep;
    memset(&tmp_ep, 0, sizeof(tmp_ep));
    UsbHsClientEpSession *ep = keep_open ? out_ep : &tmp_ep;
    u32 max_xfer = (desc->bmAttributes & 0x03) == 0x03 ? 0x40 : 0x1000;

    Result rc = usbHsIfOpenUsbEp(s, ep, 1, max_xfer, desc);
    if (R_SUCCEEDED(rc)) {
        log_printf("  [OK]   OpenUsbEp %s (addr=0x%02X attr=0x%02X maxPkt=%u)\n",
                   label, desc->bEndpointAddress, desc->bmAttributes, desc->wMaxPacketSize);
        if (!keep_open) {
            usbHsEpClose(ep);
        }
        return true;
    } else {
        log_printf("  [FAIL] OpenUsbEp %s (addr=0x%02X attr=0x%02X maxPkt=%u) rc=0x%08X\n",
                   label, desc->bEndpointAddress, desc->bmAttributes, desc->wMaxPacketSize, rc);
        return false;
    }
}

static bool test_async_rx(UsbHsClientEpSession *ep, u8 *buf, u32 req_size,
                          const char *label, u64 timeout_ns) {
    memset(buf, 0, 0x1000);
    u32 xfer_id = 0;
    Result rc = usbHsEpPostBufferAsync(ep, buf, req_size, 1, &xfer_id);
    if (R_FAILED(rc)) {
        log_printf("  [FAIL] PostBufferAsync %s rc=0x%08X\n", label, rc);
        return false;
    }

    Event *ev = usbHsEpGetXferEvent(ep);
    Result wrc = eventWait(ev, timeout_ns);
    if (R_SUCCEEDED(wrc)) {
        eventClear(ev);
        UsbHsXferReport report;
        memset(&report, 0, sizeof(report));
        u32 count = 0;
        Result rrc = usbHsEpGetXferReport(ep, &report, 1, &count);
        if (R_SUCCEEDED(rrc) && count > 0) {
            log_printf("  [OK]   RX %s: res=0x%08X transferred=%u requested=%u\n",
                       label, report.res, report.transferredSize, report.requestedSize);
            if (report.transferredSize > 0) {
                u32 dump = report.transferredSize > 64 ? 64 : report.transferredSize;
                log_hex("    data", buf, dump);
            }
            return R_SUCCEEDED(report.res);
        } else {
            log_printf("  [WARN] RX %s: GetXferReport rc=0x%08X count=%u\n", label, rrc, count);
            return false;
        }
    } else {
        log_printf("  [INFO] RX %s: timeout after %llu ms (wrc=0x%08X)\n",
                   label, (unsigned long long)(timeout_ns / 1000000ULL), wrc);
        return false;
    }
}

static s32 scan_usb_bus(const char *title, int *out_target_idx) {
    UsbHsInterfaceFilter filter;
    memset(&filter, 0, sizeof(filter));
    s32 total = 0;
    Result rc = usbHsQueryAllInterfaces(&filter, g_ifaces, sizeof(g_ifaces), &total);
    if (R_FAILED(rc)) {
        log_printf("\n[%s] usbHsQueryAllInterfaces FAILED: 0x%08X\n", title, rc);
        if (out_target_idx) *out_target_idx = -1;
        return 0;
    }
    if (total > MAX_INTERFACES) total = MAX_INTERFACES;

    log_printf("\n[%s] %d USB interface(s) visible:\n", title, total);
    int found = -1;
    for (s32 i = 0; i < total; i++) {
        UsbHsInterface *it = &g_ifaces[i];
        struct usb_interface_descriptor *id = &it->inf.interface_desc;
        log_printf("  [%d] devID=%u bus=%u VID:PID=%04X:%04X IF=%u alt=%u cls=%02X/%02X/%02X eps=%u ID=0x%X\n",
                   i, it->deviceID, it->busID,
                   it->device_desc.idVendor, it->device_desc.idProduct,
                   id->bInterfaceNumber, id->bAlternateSetting,
                   id->bInterfaceClass, id->bInterfaceSubClass, id->bInterfaceProtocol,
                   id->bNumEndpoints, (unsigned)it->inf.ID);
        for (int e = 0; e < 15; e++) {
            struct usb_endpoint_descriptor *ep = &it->inf.input_endpoint_descs[e];
            if (ep->bLength == 7 && ep->bEndpointAddress != 0) {
                log_printf("       IN  EP 0x%02X attr=0x%02X maxPkt=%u int=%u\n",
                           ep->bEndpointAddress, ep->bmAttributes, ep->wMaxPacketSize, ep->bInterval);
            }
        }
        for (int e = 0; e < 15; e++) {
            struct usb_endpoint_descriptor *ep = &it->inf.output_endpoint_descs[e];
            if (ep->bLength == 7 && ep->bEndpointAddress != 0) {
                log_printf("       OUT EP 0x%02X attr=0x%02X maxPkt=%u int=%u\n",
                           ep->bEndpointAddress, ep->bmAttributes, ep->wMaxPacketSize, ep->bInterval);
            }
        }
        if (it->device_desc.idVendor == TARGET_VID && it->device_desc.idProduct == TARGET_PID && found < 0) {
            found = i;
        }
    }
    if (out_target_idx) *out_target_idx = found;
    return total;
}

static void print_summary(const ProbeSummary *sum) {
    log_printf("\n==================== RESUMEN DE PRUEBAS ====================\n");
    log_printf("  Adaptador 0BDA:8152 detectado : %s\n", sum->found_adapter ? "SI" : "NO");
    log_printf("  Interfaz adquirida (usb:hs)   : %s\n", sum->acquired ? "SI" : "NO");
    log_printf("  [PLAN B - Config 1 Realtek]\n");
    log_printf("    OCP read PLA_IDR (MAC)      : %s\n", sum->cfg1_ocp_mac_ok ? "OK" : "FAIL");
    log_printf("    OCP read PLA_PHYSTATUS      : %s\n", sum->cfg1_ocp_phy_ok ? "OK" : "FAIL");
    log_printf("    OpenUsbEp 0x81 / 0x02 / 0x83: %s / %s / %s\n",
               sum->cfg1_ep_in_ok ? "OK" : "FAIL",
               sum->cfg1_ep_out_ok ? "OK" : "FAIL",
               sum->cfg1_ep_int_ok ? "OK" : "FAIL");
    log_printf("  [PLAN A - Config 2 CDC-ECM]\n");
    log_printf("    SET_CONFIGURATION=2         : %s (readback=%u)\n",
               sum->cfg2_set_cfg_ok ? "OK" : "FAIL", sum->cfg2_readback);
    log_printf("    usbHsIfGetAlternateIF(1)    : %s\n", sum->cfg2_get_alt1_ok ? "OK" : "FAIL");
    log_printf("    usbHsIfSetInterface(1)      : %s\n", sum->cfg2_set_alt1_ok ? "OK" : "FAIL");
    log_printf("    OpenUsbEp 0x81 / 0x02 / 0x83: %s / %s / %s\n",
               sum->cfg2_ep_in_ok ? "OK" : "FAIL",
               sum->cfg2_ep_out_ok ? "OK" : "FAIL",
               sum->cfg2_ep_int_ok ? "OK" : "FAIL");
    log_printf("    SET_ETHERNET_PACKET_FILTER  : %s\n", sum->cfg2_filter_ok ? "OK" : "FAIL");
    log_printf("    RX Int 0x83 / Bulk 0x81     : %s / %s\n",
               sum->cfg2_int_rx_ok ? "DATA" : "TIMEOUT/FAIL",
               sum->cfg2_bulk_rx_ok ? "DATA" : "TIMEOUT/FAIL");
    log_printf("    usb:hs bus cache actualizado: %s\n", sum->cfg2_bus_updated ? "SI" : "NO (sigue en cfg1)");
    log_printf("============================================================\n");
}

static u16 ipv4_checksum(const u8 *hdr, u32 len) {
    u32 sum = 0;
    for (u32 i = 0; i < len; i += 2) {
        sum += ((u32)hdr[i] << 8) | hdr[i + 1];
    }
    while (sum >> 16) {
        sum = (sum & 0xFFFF) + (sum >> 16);
    }
    return (u16)(~sum);
}

static u32 build_dhcp_discover(u8 *out, const u8 mac[6]) {
    memset(out, 0, 286);
    /* Ethernet (14 bytes) */
    memset(out + 0, 0xFF, 6);          /* Broadcast dst */
    memcpy(out + 6, mac, 6);           /* Src MAC */
    out[12] = 0x08; out[13] = 0x00;    /* EtherType IPv4 */

    /* IPv4 (20 bytes) */
    u8 *ip = out + 14;
    ip[0] = 0x45;
    ip[2] = 0x01; ip[3] = 0x10;        /* Total length = 272 */
    ip[4] = 0x12; ip[5] = 0x34;        /* Identification */
    ip[8] = 64;                        /* TTL */
    ip[9] = 17;                        /* UDP */
    memset(ip + 16, 0xFF, 4);          /* Dst 255.255.255.255 */
    u16 csum = ipv4_checksum(ip, 20);
    ip[10] = (u8)(csum >> 8);
    ip[11] = (u8)(csum & 0xFF);

    /* UDP (8 bytes) */
    u8 *udp = out + 34;
    udp[0] = 0x00; udp[1] = 68;        /* Src port 68 */
    udp[2] = 0x00; udp[3] = 67;        /* Dst port 67 */
    udp[4] = 0x00; udp[5] = 252;       /* Length = 8 + 244 */

    /* BOOTP / DHCP (244 bytes) */
    u8 *dhcp = out + 42;
    dhcp[0] = 1; dhcp[1] = 1; dhcp[2] = 6; /* BOOTREQUEST, Ethernet, HLEN=6 */
    dhcp[4] = 0x4E; dhcp[5] = 0x58; dhcp[6] = 0x52; dhcp[7] = 0x54; /* xid "NXRT" */
    dhcp[10] = 0x80; dhcp[11] = 0x00;  /* Broadcast flag */
    memcpy(dhcp + 28, mac, 6);         /* chaddr */
    dhcp[236] = 99; dhcp[237] = 130; dhcp[238] = 83; dhcp[239] = 99; /* magic */
    dhcp[240] = 53; dhcp[241] = 1; dhcp[242] = 1; /* DHCPDISCOVER */
    dhcp[243] = 55; dhcp[244] = 3; dhcp[245] = 1; dhcp[246] = 3; dhcp[247] = 6;
    dhcp[248] = 0xFF;                  /* End */
    return 286;
}

static bool test_cdc_ecm_dhcp(UsbHsClientEpSession *ep_in, UsbHsClientEpSession *ep_out,
                              const u8 mac[6]) {
    u32 pkt_len = build_dhcp_discover(g_tx_buf, mac);
    u32 sent = 0;
    Result trc = usbHsEpPostBuffer(ep_out, g_tx_buf, pkt_len, &sent);
    log_printf("  [TX]   DHCP Discover (len=%u): rc=0x%08X sent=%u\n", pkt_len, trc, sent);
    if (R_FAILED(trc)) {
        return false;
    }

    for (int attempt = 1; attempt <= 5; attempt++) {
        memset(g_rx_buf, 0, 0x1000);
        u32 xfer_id = 0;
        Result rc = usbHsEpPostBufferAsync(ep_in, g_rx_buf, 0x1000, (u64)attempt, &xfer_id);
        if (R_FAILED(rc)) {
            log_printf("  [FAIL] PostBufferAsync Bulk IN #%d rc=0x%08X\n", attempt, rc);
            return false;
        }
        Event *ev = usbHsEpGetXferEvent(ep_in);
        Result wrc = eventWait(ev, 1000000000ULL);
        if (R_FAILED(wrc)) {
            log_printf("  [INFO] Bulk IN #%d: timeout 1s\n", attempt);
            continue;
        }
        eventClear(ev);
        UsbHsXferReport rep;
        memset(&rep, 0, sizeof(rep));
        u32 cnt = 0;
        if (R_FAILED(usbHsEpGetXferReport(ep_in, &rep, 1, &cnt)) || cnt == 0) {
            continue;
        }
        log_printf("  [RX]   Bulk IN #%d: res=0x%08X bytes=%u\n",
                   attempt, rep.res, rep.transferredSize);
        if (rep.transferredSize >= 282 &&
            g_rx_buf[12] == 0x08 && g_rx_buf[13] == 0x00 &&
            g_rx_buf[23] == 17 &&
            g_rx_buf[36] == 0x00 && g_rx_buf[37] == 68 &&
            g_rx_buf[46] == 0x4E && g_rx_buf[47] == 0x58 &&
            g_rx_buf[48] == 0x52 && g_rx_buf[49] == 0x54) {
            log_printf("  [WIN!] DHCP OFFER recibido! IP ofrecida: %u.%u.%u.%u\n",
                       g_rx_buf[58], g_rx_buf[59], g_rx_buf[60], g_rx_buf[61]);
            return true;
        } else if (rep.transferredSize > 0) {
            log_hex("    trama Ethernet recibida", g_rx_buf,
                    rep.transferredSize > 64 ? 64 : rep.transferredSize);
        }
    }
    return false;
}

static void run_full_probe(void) {
    ProbeSummary sum;
    memset(&sum, 0, sizeof(sum));

    int idx = -1;
    scan_usb_bus("BUS SCAN INICIAL", &idx);
    if (idx < 0) {
        log_printf("\n[ERROR] No se encontro 0BDA:8152 en el bus USB.\n");
        log_printf("Conecta el adaptador al dock (o por OTG) y presiona A.\n");
        return;
    }
    sum.found_adapter = true;

    /* Acquire must use an entry from usbHsQueryAvailableInterfaces (valid ID). */
    UsbHsInterfaceFilter avail_filter;
    memset(&avail_filter, 0, sizeof(avail_filter));
    avail_filter.Flags = UsbHsInterfaceFilterFlags_idVendor | UsbHsInterfaceFilterFlags_idProduct;
    avail_filter.idVendor  = TARGET_VID;
    avail_filter.idProduct = TARGET_PID;

    static UsbHsInterface avail_ifaces[MAX_INTERFACES];
    s32 avail_total = 0;
    Result rc = usbHsQueryAvailableInterfaces(&avail_filter, avail_ifaces, sizeof(avail_ifaces), &avail_total);
    log_printf("\n[AVAIL VID:PID] rc=0x%08X total=%d\n", rc, avail_total);

    if (R_FAILED(rc) || avail_total <= 0) {
        memset(&avail_filter, 0, sizeof(avail_filter));
        avail_filter.Flags = UsbHsInterfaceFilterFlags_bInterfaceClass;
        avail_filter.bInterfaceClass = 0xFF;
        avail_total = 0;
        rc = usbHsQueryAvailableInterfaces(&avail_filter, avail_ifaces, sizeof(avail_ifaces), &avail_total);
        log_printf("[AVAIL cls=0xFF] rc=0x%08X total=%d\n", rc, avail_total);
    }

    if (R_FAILED(rc) || avail_total <= 0) {
        s32 acq_total = 0;
        Result arc = usbHsQueryAcquiredInterfaces(avail_ifaces, sizeof(avail_ifaces), &acq_total);
        log_printf("[ACQUIRED] rc=0x%08X total=%d\n", arc, acq_total);
        log_printf("[ERROR] No se encontro interfaz disponible para adquirir.\n");
        print_summary(&sum);
        return;
    }

    int target_avail = 0;
    for (s32 i = 0; i < avail_total; i++) {
        log_printf("  avail[%d] VID:PID=%04X:%04X IF=%u ID=0x%X\n",
                   i, avail_ifaces[i].device_desc.idVendor, avail_ifaces[i].device_desc.idProduct,
                   avail_ifaces[i].inf.interface_desc.bInterfaceNumber,
                   (unsigned)avail_ifaces[i].inf.ID);
        if (avail_ifaces[i].device_desc.idVendor == TARGET_VID &&
            avail_ifaces[i].device_desc.idProduct == TARGET_PID) {
            target_avail = i;
            break;
        }
    }

    UsbHsClientIfSession s;
    memset(&s, 0, sizeof(s));
    rc = usbHsAcquireUsbIf(&s, &avail_ifaces[target_avail]);
    if (R_FAILED(rc)) {
        log_printf("\n[ERROR] usbHsAcquireUsbIf fallo: 0x%08X\n", rc);
        print_summary(&sum);
        return;
    }
    sum.acquired = true;
    log_printf("\n[OK] Interfaz adquirida (ID=0x%X)\n", (unsigned)usbHsIfGetID(&s));

    /* ---------------- STEP 1: Raw descriptors ---------------- */
    log_printf("\n--- PASO 1: Descriptores USB (solo lectura) ---\n");
    u32 xfer = 0;
    rc = ctrl_xfer(&s, 0x80, USB_REQ_GET_DESCRIPTOR, 0x0100, 0, 18, &xfer);
    if (R_SUCCEEDED(rc) && xfer >= 18) {
        log_printf("  Device desc: bcdUSB=0x%02X%02X VID:PID=%02X%02X:%02X%02X bNumConfigurations=%u\n",
                   g_ctrl_buf[3], g_ctrl_buf[2],
                   g_ctrl_buf[9], g_ctrl_buf[8],
                   g_ctrl_buf[11], g_ctrl_buf[10],
                   g_ctrl_buf[17]);
    } else {
        log_printf("  Device desc FAILED: rc=0x%08X xfer=%u\n", rc, xfer);
    }

    u8 active_cfg = 0;
    rc = get_active_configuration(&s, &active_cfg);
    log_printf("  GET_CONFIGURATION inicial: rc=0x%08X active_cfg=%u\n", rc, active_cfg);

    rc = ctrl_xfer(&s, 0x80, USB_REQ_GET_DESCRIPTOR, 0x0200, 0, 0x100, &xfer);
    if (R_SUCCEEDED(rc)) {
        parse_config_descriptor(g_ctrl_buf, xfer, "CFG idx 0");
    } else {
        log_printf("  CFG idx 0 FAILED: rc=0x%08X\n", rc);
    }

    rc = ctrl_xfer(&s, 0x80, USB_REQ_GET_DESCRIPTOR, 0x0201, 0, 0x100, &xfer);
    if (R_SUCCEEDED(rc)) {
        parse_config_descriptor(g_ctrl_buf, xfer, "CFG idx 1");
    } else {
        log_printf("  CFG idx 1 FAILED: rc=0x%08X\n", rc);
    }

    log_string_desc(&s, 1, "Manufacturer");
    log_string_desc(&s, 2, "Product");
    log_string_desc(&s, 3, "Serial / iMACAddress");

    /* ---------------- STEP 2: Plan B (Config 1 native RTL8152B) ---------------- */
    log_printf("\n--- PASO 2: PLAN B — RTL8152B nativo en Config 1 ---\n");
    rc = rtl8152_ocp_read(&s, PLA_IDR, MCU_TYPE_PLA, BYTE_EN_DWORD, 8, &xfer);
    if (R_SUCCEEDED(rc) && xfer >= 6) {
        sum.cfg1_ocp_mac_ok = true;
        memcpy(g_adapter_mac, g_ctrl_buf, 6);
        log_printf("  [OK]   PLA_IDR (0x%04X): MAC=%02X:%02X:%02X:%02X:%02X:%02X (xfer=%u)\n",
                   PLA_IDR, g_ctrl_buf[0], g_ctrl_buf[1], g_ctrl_buf[2],
                   g_ctrl_buf[3], g_ctrl_buf[4], g_ctrl_buf[5], xfer);
    } else {
        log_printf("  [FAIL] PLA_IDR (0x%04X): rc=0x%08X xfer=%u\n", PLA_IDR, rc, xfer);
    }

    rc = rtl8152_ocp_read(&s, PLA_PHYSTATUS, MCU_TYPE_PLA, BYTE_EN_DWORD, 4, &xfer);
    if (R_SUCCEEDED(rc) && xfer >= 2) {
        sum.cfg1_ocp_phy_ok = true;
        u16 phy = (u16)(g_ctrl_buf[0] | (g_ctrl_buf[1] << 8));
        log_printf("  [OK]   PLA_PHYSTATUS (0x%04X): 0x%04X (LINK_STATUS bit1=%s)\n",
                   PLA_PHYSTATUS, phy, (phy & 0x0002) ? "UP" : "DOWN");
    } else {
        log_printf("  [FAIL] PLA_PHYSTATUS (0x%04X): rc=0x%08X xfer=%u\n", PLA_PHYSTATUS, rc, xfer);
    }

    rc = rtl8152_ocp_read(&s, PLA_RCR, MCU_TYPE_PLA, BYTE_EN_DWORD, 4, &xfer);
    if (R_SUCCEEDED(rc) && xfer >= 4) {
        u32 rcr = (u32)g_ctrl_buf[0] | ((u32)g_ctrl_buf[1] << 8) |
                  ((u32)g_ctrl_buf[2] << 16) | ((u32)g_ctrl_buf[3] << 24);
        log_printf("  [OK]   PLA_RCR (0x%04X): 0x%08X\n", PLA_RCR, rcr);
    } else {
        log_printf("  [FAIL] PLA_RCR (0x%04X): rc=0x%08X xfer=%u\n", PLA_RCR, rc, xfer);
    }

    rc = rtl8152_ocp_read(&s, PLA_TCR0, MCU_TYPE_PLA, BYTE_EN_DWORD, 4, &xfer);
    if (R_SUCCEEDED(rc) && xfer >= 4) {
        u32 tcr0 = (u32)g_ctrl_buf[0] | ((u32)g_ctrl_buf[1] << 8) |
                   ((u32)g_ctrl_buf[2] << 16) | ((u32)g_ctrl_buf[3] << 24);
        log_printf("  [OK]   PLA_TCR0 (0x%04X): 0x%08X\n", PLA_TCR0, tcr0);
    } else {
        log_printf("  [FAIL] PLA_TCR0 (0x%04X): rc=0x%08X xfer=%u\n", PLA_TCR0, rc, xfer);
    }

    struct usb_endpoint_descriptor ep_in_cfg1 = {
        .bLength = 7, .bDescriptorType = 0x05,
        .bEndpointAddress = 0x81, .bmAttributes = 0x02,
        .wMaxPacketSize = 512, .bInterval = 0
    };
    struct usb_endpoint_descriptor ep_out_cfg1 = {
        .bLength = 7, .bDescriptorType = 0x05,
        .bEndpointAddress = 0x02, .bmAttributes = 0x02,
        .wMaxPacketSize = 512, .bInterval = 0
    };
    struct usb_endpoint_descriptor ep_int_cfg1 = {
        .bLength = 7, .bDescriptorType = 0x05,
        .bEndpointAddress = 0x83, .bmAttributes = 0x03,
        .wMaxPacketSize = 2, .bInterval = 8
    };
    sum.cfg1_ep_in_ok  = test_open_ep(&s, &ep_in_cfg1,  "CFG1 Bulk IN",  NULL, false);
    sum.cfg1_ep_out_ok = test_open_ep(&s, &ep_out_cfg1, "CFG1 Bulk OUT", NULL, false);
    sum.cfg1_ep_int_ok = test_open_ep(&s, &ep_int_cfg1, "CFG1 Int IN",   NULL, false);

    /* ---------------- STEP 3: Plan A (SET_CONFIGURATION = 2) ---------------- */
    log_printf("\n--- PASO 3: PLAN A — SET_CONFIGURATION = 2 (CDC-ECM) ---\n");
    rc = set_configuration(&s, 2);
    sum.cfg2_set_cfg_ok = R_SUCCEEDED(rc);
    log_printf("  SET_CONFIGURATION(2): rc=0x%08X\n", rc);

    svcSleepThread(100000000ULL); /* 100 ms settle */

    u8 readback = 0;
    rc = get_active_configuration(&s, &readback);
    sum.cfg2_readback = readback;
    log_printf("  GET_CONFIGURATION tras cambio: rc=0x%08X active_cfg=%u\n", rc, readback);

    UsbHsInterfaceInfo inf_info;
    memset(&inf_info, 0, sizeof(inf_info));
    rc = usbHsIfGetInterface(&s, &inf_info);
    log_printf("  usbHsIfGetInterface: rc=0x%08X IF=%u alt=%u cls=%02X/%02X/%02X eps=%u\n",
               rc, inf_info.interface_desc.bInterfaceNumber,
               inf_info.interface_desc.bAlternateSetting,
               inf_info.interface_desc.bInterfaceClass,
               inf_info.interface_desc.bInterfaceSubClass,
               inf_info.interface_desc.bInterfaceProtocol,
               inf_info.interface_desc.bNumEndpoints);

    memset(&inf_info, 0, sizeof(inf_info));
    rc = usbHsIfGetAlternateInterface(&s, &inf_info, 1);
    sum.cfg2_get_alt1_ok = R_SUCCEEDED(rc);
    log_printf("  usbHsIfGetAlternateInterface(1): rc=0x%08X\n", rc);

    memset(&inf_info, 0, sizeof(inf_info));
    rc = usbHsIfSetInterface(&s, &inf_info, 1);
    sum.cfg2_set_alt1_ok = R_SUCCEEDED(rc);
    log_printf("  usbHsIfSetInterface(1): rc=0x%08X\n", rc);

    /* Test opening CDC-ECM endpoints (same addresses, int maxPkt=16) */
    struct usb_endpoint_descriptor ep_in_cfg2 = {
        .bLength = 7, .bDescriptorType = 0x05,
        .bEndpointAddress = 0x81, .bmAttributes = 0x02,
        .wMaxPacketSize = 512, .bInterval = 0
    };
    struct usb_endpoint_descriptor ep_out_cfg2 = {
        .bLength = 7, .bDescriptorType = 0x05,
        .bEndpointAddress = 0x02, .bmAttributes = 0x02,
        .wMaxPacketSize = 512, .bInterval = 0
    };
    struct usb_endpoint_descriptor ep_int_cfg2 = {
        .bLength = 7, .bDescriptorType = 0x05,
        .bEndpointAddress = 0x83, .bmAttributes = 0x03,
        .wMaxPacketSize = 16, .bInterval = 8
    };

    /* Bypass stale usb:hs cache: send raw SET_INTERFACE(IF=1, alt=1) */
    rc = ctrl_xfer(&s, 0x01, USB_REQ_SET_INTERFACE, 1, 1, 0, NULL);
    log_printf("  RAW SET_INTERFACE(IF=1, alt=1): rc=0x%08X\n", rc);
    svcSleepThread(50000000ULL); /* 50 ms settle */

    UsbHsClientEpSession ep_in_sess, ep_out_sess, ep_int_sess;
    memset(&ep_in_sess, 0, sizeof(ep_in_sess));
    memset(&ep_out_sess, 0, sizeof(ep_out_sess));
    memset(&ep_int_sess, 0, sizeof(ep_int_sess));

    sum.cfg2_ep_in_ok  = test_open_ep(&s, &ep_in_cfg2,  "CFG2 Bulk IN",  &ep_in_sess, true);
    sum.cfg2_ep_out_ok = test_open_ep(&s, &ep_out_cfg2, "CFG2 Bulk OUT", &ep_out_sess, true);
    sum.cfg2_ep_int_ok = test_open_ep(&s, &ep_int_cfg2, "CFG2 Int IN",   &ep_int_sess, true);

    rc = ctrl_xfer(&s, 0x21, CDC_SET_ETHERNET_PACKET_FILTER, CDC_PACKET_FILTER_DEFAULT, 0, 0, NULL);
    sum.cfg2_filter_ok = R_SUCCEEDED(rc);
    log_printf("  CDC SET_ETHERNET_PACKET_FILTER(0x%04X, wIndex=0): rc=0x%08X\n",
               CDC_PACKET_FILTER_DEFAULT, rc);

    if (sum.cfg2_ep_int_ok) {
        sum.cfg2_int_rx_ok = test_async_rx(&ep_int_sess, g_int_buf, 16,
                                           "CFG2 Int IN 0x83", 1000000000ULL);
        usbHsEpClose(&ep_int_sess);
    }
    if (sum.cfg2_ep_in_ok && sum.cfg2_ep_out_ok) {
        sum.cfg2_bulk_rx_ok = test_cdc_ecm_dhcp(&ep_in_sess, &ep_out_sess, g_adapter_mac);
    }
    if (sum.cfg2_ep_out_ok) usbHsEpClose(&ep_out_sess);
    if (sum.cfg2_ep_in_ok)  usbHsEpClose(&ep_in_sess);

    /* Check if Horizon updated its bus interface cache */
    int post_idx = -1;
    s32 post_total = scan_usb_bus("BUS SCAN TRAS SET_CONFIG=2", &post_idx);
    for (s32 i = 0; i < post_total; i++) {
        if (g_ifaces[i].device_desc.idVendor == TARGET_VID &&
            g_ifaces[i].device_desc.idProduct == TARGET_PID &&
            g_ifaces[i].inf.interface_desc.bInterfaceClass == 0x02) {
            sum.cfg2_bus_updated = true;
            break;
        }
    }

    /* Restore Config 1 cleanly */
    log_printf("\n--- RESTAURANDO CONFIG 1 ---\n");
    rc = set_configuration(&s, 1);
    log_printf("  SET_CONFIGURATION(1): rc=0x%08X\n", rc);

    usbHsIfClose(&s);
    print_summary(&sum);
    log_printf("\nLog guardado en: %s\n", g_log_path);
    log_printf("Copia rapida en: %s/latest.log\n", LOG_DIR);
}

static void restore_cfg1_only(void) {
    int idx = -1;
    scan_usb_bus("BUS SCAN (RESTAURAR CFG1)", &idx);
    if (idx < 0) {
        log_printf("  Adaptador 0BDA:8152 no encontrado.\n");
        return;
    }
    UsbHsClientIfSession s;
    memset(&s, 0, sizeof(s));
    Result rc = usbHsAcquireUsbIf(&s, &g_ifaces[idx]);
    if (R_SUCCEEDED(rc)) {
        rc = set_configuration(&s, 1);
        log_printf("  SET_CONFIGURATION(1): rc=0x%08X\n", rc);
        usbHsIfClose(&s);
    } else {
        log_printf("  usbHsAcquireUsbIf fallo: 0x%08X\n", rc);
    }
}

int main(int argc, char *argv[]) {
    consoleInit(NULL);
    padConfigureInput(1, HidNpadStyleSet_NpadStandard);
    PadState pad;
    padInitializeDefault(&pad);

    log_open();
    print_header();

    Result rc = usbHsInitialize();
    if (R_FAILED(rc)) {
        log_printf("[FATAL] usbHsInitialize fallo: 0x%08X\n", rc);
    } else {
        log_printf("[OK] usbHsInitialize listo.\n\n");
        log_printf("Controles:\n");
        log_printf("  [A] Ejecutar pruebas automaticas (Plan B + Plan A)\n");
        log_printf("  [X] Re-escanear bus USB\n");
        log_printf("  [Y] Restaurar SET_CONFIGURATION = 1\n");
        log_printf("  [+] Salir\n\n");
        run_full_probe();
    }

    while (appletMainLoop()) {
        padUpdate(&pad);
        u64 kDown = padGetButtonsDown(&pad);

        if (kDown & HidNpadButton_Plus) {
            break;
        }
        if (kDown & HidNpadButton_A) {
            run_full_probe();
        }
        if (kDown & HidNpadButton_X) {
            int idx = -1;
            scan_usb_bus("RE-SCAN MANUAL", &idx);
        }
        if (kDown & HidNpadButton_Y) {
            restore_cfg1_only();
        }

        consoleUpdate(NULL);
    }

    usbHsExit();
    log_close();
    consoleExit(NULL);
    return 0;
}
