<p align="center">
  <img src=".github/workflows/assets/NX-Realtek-logo.svg" alt="NX-Realtek Logo" width="90%">
</p>

<p align="center">
  <strong>Sysmodule para Nintendo Switch que habilita adaptadores Ethernet USB Realtek RTL8152B (<code>0BDA:8152</code>) de forma nativa.</strong>
</p>

<p align="center">
  <a href="https://github.com/PHDevHQ/NX-Realtek/releases/latest"><img src="https://img.shields.io/github/v/release/PHDevHQ/NX-Realtek?style=flat-square&color=0078B8" alt="Release"></a>
  <img src="https://img.shields.io/badge/Atmosph%C3%A8re-1.11.1-0078B8?style=flat-square" alt="Atmosphère">
  <img src="https://img.shields.io/badge/Horizon%20OS-22.1.0-0078B8?style=flat-square" alt="Horizon OS">
  <img src="https://img.shields.io/github/license/PHDevHQ/NX-Realtek?style=flat-square" alt="License">
</p>

---

## Instalación y configuración

> **Importante:** Solo un sysmodule puede interceptar `usb:hs` (`mitm.lst`). Si tienes instalado **NX-Tether** (`4200000000000E7B`), desactívalo o elimínalo antes de reiniciar con **NX-Realtek** (`4200000000000E7C`).

<table>
  <tr>
    <td width="54%" valign="top">
      <strong>1. Instala el sysmodule en tu microSD</strong><br>
      Descarga la última versión desde <a href="https://github.com/PHDevHQ/NX-Realtek/releases/latest">Releases</a> y extrae <code>nx-realtek-0.1.0.zip</code> en la raíz de tu tarjeta microSD.<br>
      <sub>Esto creará <code>atmosphere/contents/4200000000000E7C/</code> con <code>exefs.nsp</code>, <code>flags/boot2.flag</code>, <code>mitm.lst</code> y <code>toolbox.json</code>.</sub>
      <br><br>
      <strong>2. Conecta el adaptador y el cable de red</strong><br>
      Reinicia tu Nintendo Switch en emuMMC, conecta tu adaptador <strong>Realtek RTL8152B (<code>0BDA:8152</code>)</strong> al puerto USB del dock (o por USB-C OTG directo a la consola) y enlázalo con un cable Ethernet a tu router.
      <br><br>
      <strong>3. Verifica la conexión por cable</strong><br>
      En la consola, ve a <strong>Configuración de la consola → Internet → Configuración de Internet</strong> y confirma que el estado muestre <strong>Conexión con cable</strong> junto con tu dirección MAC e IP.
    </td>
    <td width="46%" valign="middle" align="center">
      <img src=".github/workflows/assets/NX-Realtek-connection-diagram.jpeg" alt="Diagrama de conexión NX-Realtek" width="100%">
    </td>
  </tr>
</table>

## Ficha técnica

| Propiedad | Valor |
| :--- | :--- |
| **Adaptador soportado** | Realtek RTL8152B (`0BDA:8152`) |
| **Modo USB** | CDC-ECM (Configuración 2) → virtual ASIX AX88772 |
| **Title ID** | `4200000000000E7C` |
| **Servicio de estado** | `nxrtlk` |
| **Configuración y logs** | `sdmc:/config/nx-realtek/` (`config.ini`, `log.txt`) |
| **Probado en** | Switch V1 (Erista), Horizon OS `22.1.0`, Atmosphère `1.11.1` |

<details>
<summary><strong>Detalles técnicos de funcionamiento (clic para expandir)</strong></summary>

Sin código de RNDIS, CDC-NCM ni tethering de teléfono — únicamente la implementación mínima probada en hardware real:

1. Adquiere `0BDA:8152` vía `usbHsQueryAvailableInterfaces`.
2. Lee la MAC real desde `PLA_IDR (0xC000)` (respaldo: `String[3]`).
3. Cambia el hardware a **Configuración 2** (`SET_CONFIGURATION=2`) y verifica con `GET_CONFIGURATION`.
4. Activa **IF=1 alt=1** con `RAW SET_INTERFACE(0x01, 0x0B, wValue=1, wIndex=1)` para evitar la caché desactualizada de `usb:hs`.
5. Abre Bulk IN (`0x81`, 512 B) y Bulk OUT (`0x02`, 512 B) y envía `SET_ETHERNET_PACKET_FILTER(0x000E)`.
6. Puentear tramas Ethernet crudas con el adaptador virtual **ASIX AX88772** expuesto al módulo `eth` del sistema.

</details>

## Compilación automática en GitHub Actions

1. Haz un *fork* o sube los cambios a tu repositorio.
2. En la pestaña **Actions**, el workflow **Build NX-Realtek Sysmodule** descargará `Atmosphere-libs` (commit `e4100b5`, compatible con FW `22.1.0` y GCC 16), compilará el sysmodule y empaquetará **`nx-realtek-0.1.0.zip`**.
3. Descarga el artifact **`nx-realtek-sysmodule`**.

## Recuperación rápida

- Si en algún arranque falla el modo *bridge*, el *crash guard* (`guard.tmp`) baja automáticamente `mode=1` en el siguiente reinicio.
- Para desactivarlo por completo, borra `sdmc:/atmosphere/contents/4200000000000E7C/`.

## Créditos

Basado en el adaptador virtual ASIX AX88772 y la capa `usb:hs` MITM de [NX-Tether](https://github.com/dvnvdx/NX-Tether) por `dvnvdx`.
