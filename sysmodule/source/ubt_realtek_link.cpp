/*
 * NX-Realtek: Pure Realtek RTL8152B (0BDA:8152) CDC-ECM link driver.
 *
 * Verified on Nintendo Switch V1 (FW 22.1.0, Atmosphère 1.11.1):
 *   1. Acquire IF=0 via usbHsQueryAvailableInterfaces (0BDA:8152).
 *   2. Read real MAC from PLA_IDR (0xC000), fallback to String[3].
 *   3. Bypass usb:hs config limitation with raw SET_CONFIGURATION(2).
 *   4. Verify GET_CONFIGURATION == 2.
 *   5. Bypass stale usb:hs interface cache with raw SET_INTERFACE(IF=1, alt=1).
 *   6. Open Bulk IN (0x81, 512) and Bulk OUT (0x02, 512).
 *   7. Send CDC SET_ETHERNET_PACKET_FILTER (0x21, 0x43, 0x000E, wIndex=0).
 *   8. Bridge raw Ethernet frames between 0x81/0x02 and virtual AX88772.
 */
#include "ubt_phone_link.hpp"
#include "ubt_virtual_adapter.hpp"
#include "ubt_config.hpp"
#include "ubt_guard.hpp"
#include "ubt_log.hpp"

#include <algorithm>
#include <atomic>
#include <cstring>

namespace ams::ubt::link {

    namespace {

        constexpr u16 TargetVid = 0x0BDA;
        constexpr u16 TargetPid = 0x8152;

        /* Standard USB requests */
        constexpr u8 UsbReqGetDescriptor     = 0x06;
        constexpr u8 UsbReqGetConfiguration  = 0x08;
        constexpr u8 UsbReqSetConfiguration  = 0x09;
        constexpr u8 UsbReqSetInterface      = 0x0B;

        /* CDC-ECM class request */
        constexpr u8  CdcSetEthernetPacketFilter = 0x43;
        constexpr u16 CdcPacketFilterDefault     = 0x000E; /* directed | broadcast | all_multicast */

        /* Realtek OCP register read (Config 1 before switch) */
        constexpr u8  RtlReqTypeRead = 0xC0;
        constexpr u8  RtlReqGetRegs  = 0x05;
        constexpr u16 McuTypePla     = 0x0100;
        constexpr u8  ByteEnDword    = 0xFF;
        constexpr u16 PlaIdr         = 0xC000;

        /* Transfer sizing */
        constexpr s32    MaxInterfaces   = 16;
        constexpr size_t MaxRxUrbs       = 4;
        constexpr size_t MaxTxUrbs       = 4;
        constexpr u32    RxBufferSize    = 0x1000;
        constexpr u32    TxBufferSize    = 0x1000;
        constexpr u32    BulkMaxPacket   = 512;
        constexpr u32    TxQueueSlots    = 64;
        constexpr u64    MsToNs          = 1'000'000ULL;
        constexpr u64    ControlTimeoutMs = 2000;

        struct LinkContext {
            bool                  if_open     = false;
            bool                  ep_in_open  = false;
            bool                  ep_out_open = false;
            size_t                rx_urb_count = 1;
            size_t                tx_urb_count = 1;
            ::UsbHsInterface      if_info     = {};
            ::UsbHsClientIfSession if_session = {};
            ::UsbHsClientEpSession ep_in      = {};
            ::UsbHsClientEpSession ep_out     = {};
            u8                    mac[6]      = {};
        };

        /* Page-aligned USB DMA buffers */
        alignas(0x1000) u8 g_ctrl_buf[0x1000];
        alignas(0x1000) u8 g_tx_buf[MaxTxUrbs][TxBufferSize];
        alignas(0x1000) u8 g_rx_buf[MaxRxUrbs][RxBufferSize];
        ::UsbHsInterface g_interfaces[MaxInterfaces];

        /* TX ring queue */
        constinit os::SdkMutex g_tx_lock;
        util::TypedStorage<os::Event> g_tx_event_storage;
        u8  g_tx_queue[TxQueueSlots][FrameSlotSize];
        u16 g_tx_len[TxQueueSlots];
        u32 g_tx_head  = 0;
        u32 g_tx_count = 0;

        /* Status & synchronization */
        constinit os::SdkMutex g_io_lock;
        constinit os::SdkMutex g_status_lock;
        std::atomic<bool> g_link_up{false};
        std::atomic<bool> g_link_failed{false};
        std::atomic<bool> g_bridge_enabled{true};
        std::atomic<bool> g_relink_requested{false};

        LinkContext g_ctx;
        u8  g_state       = LinkState_Idle;
        u8  g_mac[6]      = {};
        u32 g_last_error  = 0;
        char g_message[64] = "Waiting for RTL8152B (0BDA:8152)";

        std::atomic<u64> g_rx_packets{0};
        std::atomic<u64> g_rx_bytes{0};
        std::atomic<u64> g_tx_packets{0};
        std::atomic<u64> g_tx_bytes{0};
        std::atomic<u64> g_rx_dropped{0};
        std::atomic<u64> g_tx_dropped{0};

        alignas(os::ThreadStackAlignment) u8 g_link_stack[0x10000];
        alignas(os::ThreadStackAlignment) u8 g_tx_stack[0x8000];
        os::ThreadType g_link_thread;
        os::ThreadType g_tx_thread;

        os::Event &GetTxEvent() {
            return util::GetReference(g_tx_event_storage);
        }

        s64 NowMs() {
            return os::ConvertToTimeSpan(os::GetSystemTick()).GetMilliSeconds();
        }

        void SetMessage(const char *msg) {
            std::scoped_lock lk(g_status_lock);
            util::Strlcpy(g_message, msg, sizeof(g_message));
        }

        void SetLastError(Result rc) {
            std::scoped_lock lk(g_status_lock);
            g_last_error = rc.GetValue();
        }

        int HexValue(u16 c) {
            if (c >= '0' && c <= '9') return c - '0';
            if (c >= 'A' && c <= 'F') return c - 'A' + 10;
            if (c >= 'a' && c <= 'f') return c - 'a' + 10;
            return -1;
        }

        Result ControlTransfer(LinkContext &ctx, u8 bmRequestType, u8 bRequest,
                               u16 wValue, u16 wIndex, u16 wLength, u32 *out_xfer = nullptr) {
            u32 transferred = 0;
            if (wLength > sizeof(g_ctrl_buf)) {
                wLength = sizeof(g_ctrl_buf);
            }
            if ((bmRequestType & 0x80) != 0) {
                std::memset(g_ctrl_buf, 0, sizeof(g_ctrl_buf));
            }
            const Result rc = usbHsIfCtrlXfer(std::addressof(ctx.if_session),
                                              bmRequestType, bRequest, wValue, wIndex,
                                              wLength, g_ctrl_buf, std::addressof(transferred));
            if (out_xfer) {
                *out_xfer = transferred;
            }
            if (R_FAILED(rc)) {
                SetLastError(rc);
            }
            return rc;
        }

        void GenerateLocalMac(u8 mac[6]) {
            mac[0] = 0x02;
            mac[1] = 0x52; /* 'R' */
            mac[2] = 0x54; /* 'T' */
            mac[3] = 0x4C; /* 'L' */
            mac[4] = 0x81;
            mac[5] = 0x52;
        }

        void ReadAdapterMac(LinkContext &ctx) {
            /* 1. Try native RTL8152B PLA_IDR register while still on Config 1 */
            u32 xfer = 0;
            if (R_SUCCEEDED(ControlTransfer(ctx, RtlReqTypeRead, RtlReqGetRegs, PlaIdr,
                                            static_cast<u16>(McuTypePla | ByteEnDword), 8, std::addressof(xfer))) &&
                xfer >= 6) {
                std::memcpy(ctx.mac, g_ctrl_buf, 6);
                UBT_LOG_I("rtl: MAC from PLA_IDR = %02x:%02x:%02x:%02x:%02x:%02x",
                          ctx.mac[0], ctx.mac[1], ctx.mac[2], ctx.mac[3], ctx.mac[4], ctx.mac[5]);
                return;
            }

            /* 2. Fallback: String descriptor index 3 (Serial / iMACAddress) */
            if (R_SUCCEEDED(ControlTransfer(ctx, 0x80, UsbReqGetDescriptor, 0x0303, 0x0409, 0xFF, std::addressof(xfer))) &&
                xfer >= 2 + 24 && g_ctrl_buf[1] == 0x03) {
                bool ok = true;
                for (int i = 0; i < 6; ++i) {
                    const int hi = HexValue(ReadLe16(g_ctrl_buf + 2 + 4 * i));
                    const int lo = HexValue(ReadLe16(g_ctrl_buf + 4 + 4 * i));
                    if (hi < 0 || lo < 0) { ok = false; break; }
                    ctx.mac[i] = static_cast<u8>((hi << 4) | lo);
                }
                if (ok) {
                    UBT_LOG_I("rtl: MAC from String[3] = %02x:%02x:%02x:%02x:%02x:%02x",
                              ctx.mac[0], ctx.mac[1], ctx.mac[2], ctx.mac[3], ctx.mac[4], ctx.mac[5]);
                    return;
                }
            }

            /* 3. Fallback: locally administered MAC */
            GenerateLocalMac(ctx.mac);
            UBT_LOG_I("rtl: using fallback MAC = %02x:%02x:%02x:%02x:%02x:%02x",
                      ctx.mac[0], ctx.mac[1], ctx.mac[2], ctx.mac[3], ctx.mac[4], ctx.mac[5]);
        }

        bool FindRealtekInterface(LinkContext &ctx) {
            ::UsbHsInterfaceFilter filter = {};
            filter.Flags = UsbHsInterfaceFilterFlags_idVendor | UsbHsInterfaceFilterFlags_idProduct;
            filter.idVendor  = TargetVid;
            filter.idProduct = TargetPid;

            s32 total = 0;
            const Result rc = usbHsQueryAvailableInterfaces(std::addressof(filter), g_interfaces,
                                                            sizeof(g_interfaces), std::addressof(total));
            if (R_FAILED(rc) || total <= 0) {
                return false;
            }
            ctx.if_info = g_interfaces[0];
            return true;
        }

        void TearDown(LinkContext &ctx) {
            g_link_up = false;
            GetVirtualAdapter().Detach();

            std::scoped_lock lk(g_io_lock);
            if (ctx.ep_in_open)  { usbHsEpClose(std::addressof(ctx.ep_in));  ctx.ep_in_open = false; }
            if (ctx.ep_out_open) { usbHsEpClose(std::addressof(ctx.ep_out)); ctx.ep_out_open = false; }
            if (ctx.if_open) {
                /* Restore Config 1 cleanly before releasing */
                R_DISCARD(ControlTransfer(ctx, 0x00, UsbReqSetConfiguration, 1, 0, 0));
                usbHsIfClose(std::addressof(ctx.if_session));
                ctx.if_open = false;
            }

            std::scoped_lock tx(g_tx_lock);
            g_tx_head  = 0;
            g_tx_count = 0;
        }

        Result BringUp(LinkContext &ctx) {
            UBT_LOG_I("rtl: acquiring 0BDA:8152 (IF=%u ID=0x%x)",
                      ctx.if_info.inf.interface_desc.bInterfaceNumber,
                      static_cast<unsigned>(ctx.if_info.inf.ID));

            R_TRY(usbHsAcquireUsbIf(std::addressof(ctx.if_session), std::addressof(ctx.if_info)));
            ctx.if_open = true;

            /* Read MAC while still on Config 1 */
            ReadAdapterMac(ctx);

            /* Switch hardware to Configuration 2 (CDC-ECM) */
            R_TRY(ControlTransfer(ctx, 0x00, UsbReqSetConfiguration, 2, 0, 0));
            os::SleepThread(TimeSpan::FromMilliSeconds(100));

            u32 xfer = 0;
            R_TRY(ControlTransfer(ctx, 0x80, UsbReqGetConfiguration, 0, 0, 1, std::addressof(xfer)));
            if (xfer < 1 || g_ctrl_buf[0] != 2) {
                UBT_LOG_E("rtl: GET_CONFIGURATION returned %u (expected 2)", xfer ? g_ctrl_buf[0] : 0);
                return MAKERESULT(140, 999);
            }

            /* Bypass stale usb:hs cache: activate CDC-ECM Data IF=1 alt=1 directly */
            R_TRY(ControlTransfer(ctx, 0x01, UsbReqSetInterface, 1, 1, 0));
            os::SleepThread(TimeSpan::FromMilliSeconds(50));

            /* Open Bulk IN (0x81) and Bulk OUT (0x02) endpoints */
            struct usb_endpoint_descriptor ep_in_desc = {
                .bLength          = 7,
                .bDescriptorType  = 0x05,
                .bEndpointAddress = 0x81,
                .bmAttributes     = 0x02,
                .wMaxPacketSize   = static_cast<u16>(BulkMaxPacket),
                .bInterval        = 0,
            };
            struct usb_endpoint_descriptor ep_out_desc = {
                .bLength          = 7,
                .bDescriptorType  = 0x05,
                .bEndpointAddress = 0x02,
                .bmAttributes     = 0x02,
                .wMaxPacketSize   = static_cast<u16>(BulkMaxPacket),
                .bInterval        = 0,
            };

            ctx.rx_urb_count = std::clamp<size_t>(config::Get().rx_urbs, 1, MaxRxUrbs);
            if (const Result rc = usbHsIfOpenUsbEp(std::addressof(ctx.if_session), std::addressof(ctx.ep_in),
                                                   static_cast<u16>(ctx.rx_urb_count), RxBufferSize, std::addressof(ep_in_desc));
                R_FAILED(rc)) {
                UBT_LOG_I("rtl: OpenUsbEp 0x81 with %zu URBs failed (0x%x), retrying with 1", ctx.rx_urb_count, rc.GetValue());
                ctx.rx_urb_count = 1;
                R_TRY(usbHsIfOpenUsbEp(std::addressof(ctx.if_session), std::addressof(ctx.ep_in),
                                       1, RxBufferSize, std::addressof(ep_in_desc)));
            }
            ctx.ep_in_open = true;

            ctx.tx_urb_count = MaxTxUrbs;
            if (const Result rc = usbHsIfOpenUsbEp(std::addressof(ctx.if_session), std::addressof(ctx.ep_out),
                                                   static_cast<u16>(ctx.tx_urb_count), TxBufferSize, std::addressof(ep_out_desc));
                R_FAILED(rc)) {
                UBT_LOG_I("rtl: OpenUsbEp 0x02 with %zu URBs failed (0x%x), retrying with 1", ctx.tx_urb_count, rc.GetValue());
                ctx.tx_urb_count = 1;
                R_TRY(usbHsIfOpenUsbEp(std::addressof(ctx.if_session), std::addressof(ctx.ep_out),
                                       1, TxBufferSize, std::addressof(ep_out_desc)));
            }
            ctx.ep_out_open = true;

            /* Enable directed, broadcast, and multicast Ethernet frames */
            R_DISCARD(ControlTransfer(ctx, 0x21, CdcSetEthernetPacketFilter, CdcPacketFilterDefault, 0, 0));

            {
                std::scoped_lock st(g_status_lock);
                std::memcpy(g_mac, ctx.mac, sizeof(g_mac));
            }
            UBT_LOG_I("rtl: CDC-ECM link UP (rx_urbs=%zu, tx_urbs=%zu)", ctx.rx_urb_count, ctx.tx_urb_count);
            R_SUCCEED();
        }

        bool IsDeviceGone(LinkContext &ctx) {
            ::Event *event = usbHsGetInterfaceStateChangeEvent();
            if (R_FAILED(eventWait(event, 0))) {
                return false;
            }
            eventClear(event);

            s32 total = 0;
            if (R_FAILED(usbHsQueryAcquiredInterfaces(g_interfaces, sizeof(g_interfaces), std::addressof(total)))) {
                return false;
            }
            total = std::min<s32>(total, MaxInterfaces);
            for (s32 i = 0; i < total; ++i) {
                if (g_interfaces[i].inf.ID == usbHsIfGetID(std::addressof(ctx.if_session))) {
                    return false;
                }
            }
            return true;
        }

        void TxThreadFunction(void *) {
            u32 logged_errors = 0;
            ::UsbHsXferReport reports[MaxTxUrbs];

            while (true) {
                GetTxEvent().Wait();

                bool pending[MaxTxUrbs] = {};
                u32  xfer_ids[MaxTxUrbs] = {};
                u16  pending_len[MaxTxUrbs] = {};
                size_t inflight = 0;
                const size_t tx_n = std::clamp<size_t>(g_ctx.tx_urb_count, 1, MaxTxUrbs);

                while (g_link_up.load() && !g_link_failed.load()) {
                    /* Fill all free TX URB slots directly from g_tx_queue (single memcpy) */
                    while (inflight < tx_n && g_link_up.load() && !g_link_failed.load()) {
                        size_t slot = tx_n;
                        for (size_t i = 0; i < tx_n; ++i) {
                            if (!pending[i]) {
                                slot = i;
                                break;
                            }
                        }
                        if (slot >= tx_n) {
                            break;
                        }

                        size_t length = 0;
                        {
                            std::scoped_lock lk(g_tx_lock);
                            if (g_tx_count == 0) {
                                break;
                            }
                            length = g_tx_len[g_tx_head];
                            std::memcpy(g_tx_buf[slot], g_tx_queue[g_tx_head], length);
                            g_tx_head = (g_tx_head + 1) % TxQueueSlots;
                            --g_tx_count;
                        }

                        /* Pad by 1 byte if exact multiple of 512 to guarantee a short USB packet */
                        size_t total = length;
                        if ((total % BulkMaxPacket) == 0) {
                            g_tx_buf[slot][total++] = 0;
                        }

                        Result rc;
                        {
                            std::scoped_lock io(g_io_lock);
                            if (!g_ctx.ep_out_open) {
                                break;
                            }
                            rc = usbHsEpPostBufferAsync(std::addressof(g_ctx.ep_out), g_tx_buf[slot],
                                                        static_cast<u32>(total), static_cast<u64>(slot),
                                                        std::addressof(xfer_ids[slot]));
                        }
                        if (R_FAILED(rc)) {
                            g_tx_dropped.fetch_add(1);
                            SetLastError(rc);
                            if (logged_errors < 5) {
                                ++logged_errors;
                                UBT_LOG_E("rtl: TX post error (rc=0x%x, slot=%zu)", rc.GetValue(), slot);
                            }
                            g_link_failed = true;
                            break;
                        }

                        pending[slot] = true;
                        pending_len[slot] = static_cast<u16>(length);
                        ++inflight;
                    }

                    if (!g_link_up.load() || g_link_failed.load() || inflight == 0) {
                        break;
                    }

                    ::Event *ev = nullptr;
                    {
                        std::scoped_lock io(g_io_lock);
                        if (!g_ctx.ep_out_open) {
                            break;
                        }
                        ev = usbHsEpGetXferEvent(std::addressof(g_ctx.ep_out));
                    }
                    if (const Result wait_rc = eventWait(ev, ControlTimeoutMs * MsToNs); R_FAILED(wait_rc)) {
                        if (g_link_up.load()) {
                            g_tx_dropped.fetch_add(inflight);
                            SetLastError(wait_rc);
                            if (logged_errors < 5) {
                                ++logged_errors;
                                UBT_LOG_E("rtl: TX wait error (rc=0x%x, inflight=%zu)", wait_rc.GetValue(), inflight);
                            }
                            g_link_failed = true;
                        }
                        break;
                    }
                    eventClear(ev);

                    u32 cnt = 0;
                    Result reap_rc;
                    {
                        std::scoped_lock io(g_io_lock);
                        if (!g_ctx.ep_out_open) {
                            break;
                        }
                        reap_rc = usbHsEpGetXferReport(std::addressof(g_ctx.ep_out), reports,
                                                       static_cast<u32>(MaxTxUrbs), std::addressof(cnt));
                    }
                    if (R_FAILED(reap_rc)) {
                        if (g_link_up.load()) {
                            g_tx_dropped.fetch_add(inflight);
                            SetLastError(reap_rc);
                            if (logged_errors < 5) {
                                ++logged_errors;
                                UBT_LOG_E("rtl: TX reap error (rc=0x%x, cnt=%u)", reap_rc.GetValue(), cnt);
                            }
                            g_link_failed = true;
                        }
                        break;
                    }
                    if (cnt == 0) {
                        continue;
                    }

                    for (u32 r = 0; r < cnt; ++r) {
                        const size_t slot = static_cast<size_t>(reports[r].id);
                        if (slot >= tx_n || !pending[slot]) {
                            continue;
                        }
                        pending[slot] = false;
                        --inflight;

                        if (R_FAILED(reports[r].res)) {
                            g_tx_dropped.fetch_add(1);
                            SetLastError(reports[r].res);
                            if (logged_errors < 5) {
                                ++logged_errors;
                                UBT_LOG_E("rtl: TX error (res=0x%x)", reports[r].res);
                            }
                            g_link_failed = true;
                            break;
                        }

                        g_tx_packets.fetch_add(1);
                        g_tx_bytes.fetch_add(pending_len[slot]);
                    }
                }
            }
        }

        void RunRxLoop(LinkContext &ctx) {
            bool pending[MaxRxUrbs] = {};
            u32  xfer_ids[MaxRxUrbs] = {};
            const size_t n = ctx.rx_urb_count;

            auto submit = [&](size_t slot) -> bool {
                const Result rc = usbHsEpPostBufferAsync(std::addressof(ctx.ep_in), g_rx_buf[slot],
                                                         RxBufferSize, static_cast<u64>(slot),
                                                         std::addressof(xfer_ids[slot]));
                if (R_FAILED(rc)) {
                    SetLastError(rc);
                    return false;
                }
                pending[slot] = true;
                return true;
            };

            for (size_t i = 0; i < n; ++i) {
                if (!submit(i)) {
                    g_link_failed = true;
                    return;
                }
            }

            s64 last_tick_ms = NowMs();
            ::Event *ev = usbHsEpGetXferEvent(std::addressof(ctx.ep_in));
            ::UsbHsXferReport reports[MaxRxUrbs];

            while (g_link_up.load() && !g_link_failed.load() && !g_relink_requested.load()) {
                if (R_SUCCEEDED(eventWait(ev, 100 * MsToNs))) {
                    eventClear(ev);
                    u32 count = 0;
                    if (R_SUCCEEDED(usbHsEpGetXferReport(std::addressof(ctx.ep_in), reports,
                                                         static_cast<u32>(MaxRxUrbs), std::addressof(count)))) {
                        for (u32 r = 0; r < count; ++r) {
                            const size_t slot = static_cast<size_t>(reports[r].id);
                            if (slot >= n) {
                                continue;
                            }
                            pending[slot] = false;

                            if (R_SUCCEEDED(reports[r].res) && reports[r].transferredSize >= 14) {
                                const size_t len = reports[r].transferredSize;
                                if (len <= EthernetFrameMax) {
                                    g_rx_packets.fetch_add(1);
                                    g_rx_bytes.fetch_add(len);
                                    GetVirtualAdapter().DeliverFrame(g_rx_buf[slot], len);
                                } else {
                                    g_rx_dropped.fetch_add(1);
                                }
                            } else if (R_FAILED(reports[r].res)) {
                                SetLastError(reports[r].res);
                                UBT_LOG_E("rtl: RX error (res=0x%x, slot=%zu)", reports[r].res, slot);
                                g_link_failed = true;
                                break;
                            }

                            if (!g_link_failed.load() && !submit(slot)) {
                                UBT_LOG_E("rtl: RX resubmit failed (slot=%zu)", slot);
                                g_link_failed = true;
                                break;
                            }
                        }
                        GetVirtualAdapter().FlushFrames();
                    }
                }

                const s64 now = NowMs();
                if (now - last_tick_ms >= 100) {
                    last_tick_ms = now;
                    if (IsDeviceGone(ctx)) {
                        UBT_LOG_I("rtl: adapter unplugged");
                        break;
                    }
                    GetVirtualAdapter().Tick();
                    guard::Poll();
                }
            }
        }

        void LinkThreadFunction(void *) {
            if (config::Get().mode == Mode_Off) {
                SetMessage("Disabled (mode=0)");
                return;
            }

            if (const Result rc = usbHsInitialize(); R_FAILED(rc)) {
                SetLastError(rc);
                SetMessage("usbHsInitialize failed");
                UBT_LOG_E("rtl: usbHsInitialize failed: 0x%x", rc.GetValue());
                return;
            }

            while (true) {
                g_relink_requested = false;
                g_link_failed = false;

                if (!FindRealtekInterface(g_ctx)) {
                    {
                        std::scoped_lock lk(g_status_lock);
                        g_state = LinkState_Idle;
                    }
                    SetMessage("Waiting for RTL8152B (0BDA:8152)");
                    os::SleepThread(TimeSpan::FromMilliSeconds(500));
                    GetVirtualAdapter().Tick();
                    guard::Poll();
                    continue;
                }

                {
                    std::scoped_lock lk(g_status_lock);
                    g_state = LinkState_Initializing;
                }
                SetMessage("Initializing RTL8152B CDC-ECM");

                if (const Result rc = BringUp(g_ctx); R_FAILED(rc)) {
                    SetLastError(rc);
                    TearDown(g_ctx);
                    {
                        std::scoped_lock lk(g_status_lock);
                        g_state = LinkState_Failed;
                    }
                    SetMessage("RTL8152B init failed (see log)");
                    UBT_LOG_E("rtl: BringUp failed: 0x%x", rc.GetValue());
                    os::SleepThread(TimeSpan::FromSeconds(2));
                    continue;
                }

                {
                    std::scoped_lock lk(g_status_lock);
                    g_state = LinkState_Up;
                }
                g_link_up = true;
                SetMessage("RTL8152B CDC-ECM UP");

                const bool want_adapter = (config::Get().mode == Mode_Bridge) && g_bridge_enabled.load();
                if (want_adapter) {
                    guard::Arm();
                    GetVirtualAdapter().Attach(g_ctx.mac, std::addressof(g_ctx.if_info));
                }

                RunRxLoop(g_ctx);

                TearDown(g_ctx);
                os::SleepThread(TimeSpan::FromMilliSeconds(500));
            }
        }

    }

    void Launch() {
        util::ConstructAt(g_tx_event_storage, os::EventClearMode_AutoClear);
        LaunchVirtualAdapterThread();

        R_ABORT_UNLESS(os::CreateThread(std::addressof(g_tx_thread), TxThreadFunction, nullptr,
                                        g_tx_stack, sizeof(g_tx_stack), 21));
        os::SetThreadNamePointer(std::addressof(g_tx_thread), "nxrtlk::Tx");
        os::StartThread(std::addressof(g_tx_thread));

        R_ABORT_UNLESS(os::CreateThread(std::addressof(g_link_thread), LinkThreadFunction, nullptr,
                                        g_link_stack, sizeof(g_link_stack), 21));
        os::SetThreadNamePointer(std::addressof(g_link_thread), "nxrtlk::Link");
        os::StartThread(std::addressof(g_link_thread));
    }

    bool SendFrame(const u8 *frame, size_t length) {
        if (length < 14 || length > EthernetFrameMax || !g_link_up.load()) {
            g_tx_dropped.fetch_add(1);
            return false;
        }
        bool need_signal = false;
        {
            std::scoped_lock lk(g_tx_lock);
            if (g_tx_count == TxQueueSlots) {
                g_tx_dropped.fetch_add(1);
                return false;
            }
            need_signal = (g_tx_count == 0);
            const u32 slot = (g_tx_head + g_tx_count) % TxQueueSlots;
            std::memcpy(g_tx_queue[slot], frame, length);
            g_tx_len[slot] = static_cast<u16>(length);
            ++g_tx_count;
        }
        if (need_signal) {
            GetTxEvent().Signal();
        }
        return true;
    }

    void SetBridgeEnabled(bool enabled) {
        g_bridge_enabled = enabled;
    }

    void RequestRelink() {
        g_relink_requested = true;
    }

    void FillStatus(Status *status) {
        {
            std::scoped_lock lk(g_status_lock);
            status->link_state    = g_state;
            status->link_protocol = g_link_up.load() ? LinkProtocol_Ecm : LinkProtocol_None;
            status->phone_vid     = TargetVid;
            status->phone_pid     = TargetPid;
            std::memcpy(status->mac, g_mac, sizeof(status->mac));
            status->last_error    = g_last_error;
            status->dhcp_offer_ip = 0;
            std::memcpy(status->message, g_message, sizeof(status->message));
        }
        status->bridge_enabled = g_bridge_enabled.load();
        status->rx_packets     = g_rx_packets.load();
        status->rx_bytes       = g_rx_bytes.load();
        status->tx_packets     = g_tx_packets.load();
        status->tx_bytes       = g_tx_bytes.load();
        status->rx_dropped     = g_rx_dropped.load();
        status->tx_dropped     = g_tx_dropped.load();
    }

}
