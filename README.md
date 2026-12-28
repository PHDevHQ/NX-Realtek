<p align="center">
  <img src=".github/workflows/assets/NX-Realtek-logo.svg" alt="NX-Realtek Logo" width="90%">
</p>

<p align="center">
  <strong>A Nintendo Switch sysmodule that natively enables Realtek RTL8152B (<code>0BDA:8152</code>) USB Ethernet adapters.</strong>
</p>

<p align="center">
  <a href="https://github.com/PHDevHQ/NX-Realtek/releases/latest"><img src="https://img.shields.io/github/v/release/PHDevHQ/NX-Realtek?style=flat-square&color=0078B8" alt="Release"></a>
  <img src="https://img.shields.io/badge/Atmosph%C3%A8re-1.11.1-0078B8?style=flat-square" alt="Atmosphère">
  <img src="https://img.shields.io/badge/Horizon%20OS-22.1.0-0078B8?style=flat-square" alt="Horizon OS">
  <img src="https://img.shields.io/github/license/PHDevHQ/NX-Realtek?style=flat-square" alt="License">
</p>

---

## Why Does This Project Exist?

The Wi-Fi module on my Nintendo Switch stopped working, and I didn't want to buy another Ethernet adapter just to get back online. I already had an **Amazon Ethernet Adapter (model / PN: `PS92LQ`)** built around the **Realtek RTL8152B** chipset, which isn't natively supported by the Switch (the system expects an ASIX AX88772 chip).

That's how **NX-Realtek** started: a lightweight sysmodule dedicated solely to the `RTL8152B`, putting the hardware I already owned to work to bring wired networking back to the console without spending extra money.

## Installation & Setup

> **Important:** Only one sysmodule can intercept `usb:hs` (`mitm.lst`). If you have **NX-Tether** (`4200000000000E7B`) installed, disable or remove it before enabling **NX-Realtek** (`4200000000000E7C`).

<table>
  <tr>
    <td width="50%" valign="middle">
      <strong>1. Install to your microSD card</strong><br>
      Extract <a href="https://github.com/PHDevHQ/NX-Realtek/releases/latest"><code>nx-realtek-0.1.0.zip</code></a> to the root of your SD card and reboot into emuMMC.
      <br><br>
      <strong>2. Connect the adapter</strong><br>
      Plug the <strong>RTL8152B</strong> adapter into your dock's USB port (or via USB-C OTG) and connect it to your router with an Ethernet cable.
      <br><br>
      <strong>3. Verify on your Switch</strong><br>
      Go to <strong>System Settings → Internet</strong> and confirm it shows a <strong>Wired connection</strong> with your MAC and IP address.
    </td>
    <td width="50%" valign="middle" align="center">
      <img src=".github/workflows/assets/NX-Realtek-connection-diagram.jpeg" alt="Connection diagram using an Amazon RTL8152B Ethernet adapter" width="100%">
    </td>
  </tr>
</table>

<sub>This creates <code>atmosphere/contents/4200000000000E7C/</code> containing <code>exefs.nsp</code>, <code>flags/boot2.flag</code>, <code>mitm.lst</code>, and <code>toolbox.json</code>.</sub>

## Specifications

| Property | Value |
| :--- | :--- |
| **Tested adapter** | Amazon Ethernet Adapter (`PN: PS92LQ`) — Realtek RTL8152B (`0BDA:8152`) |
| **USB mode** | CDC-ECM (Configuration 2) → virtual ASIX AX88772 |
| **Title ID** | `4200000000000E7C` |
| **Status service** | `nxrtlk` |
| **Config & logs** | `sdmc:/config/nx-realtek/` (`config.ini`, `log.txt`) |
| **Tested on** | Switch V1 (Erista), Horizon OS `22.1.0`, Atmosphère `1.11.1` |

<details>
<summary><strong>How it works under the hood (click to expand)</strong></summary>

No RNDIS, CDC-NCM, or phone tethering code—just the minimal implementation verified on real hardware:

1. Acquires `0BDA:8152` via `usbHsQueryAvailableInterfaces`.
2. Reads the real MAC address from `PLA_IDR (0xC000)` (fallback: `String[3]`).
3. Switches the device to **Configuration 2** (`SET_CONFIGURATION=2`) and verifies it with `GET_CONFIGURATION`.
4. Activates **IF=1 alt=1** using `RAW SET_INTERFACE(0x01, 0x0B, wValue=1, wIndex=1)` to bypass `usb:hs`'s stale cache.
5. Opens Bulk IN (`0x81`, 512 B) and Bulk OUT (`0x02`, 512 B) and sends `SET_ETHERNET_PACKET_FILTER(0x000E)`.
6. Bridges raw Ethernet frames with the virtual **ASIX AX88772** adapter exposed to the system's `eth` module.

</details>

## Automated Build with GitHub Actions

1. Fork this repository or upload your changes.
2. Under **Actions**, the **Build NX-Realtek Sysmodule** workflow fetches `Atmosphere-libs` (commit `e4100b5`, compatible with FW `22.1.0` and GCC 16), builds the sysmodule, and packages **`nx-realtek-0.1.0.zip`**.
3. Download the **`nx-realtek-sysmodule`** artifact.

## Quick Recovery

- If bridge mode fails during boot, the crash guard (`guard.tmp`) automatically drops back to `mode=1` on the next reboot.
- To disable the sysmodule completely, delete `sdmc:/atmosphere/contents/4200000000000E7C/`.

## Credits

Built on top of the virtual ASIX AX88772 adapter and `usb:hs` MITM layer from [NX-Tether](https://github.com/dvnvdx/NX-Tether) by `dvnvdx`.
