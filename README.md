<p align="center">
  <img src="https://raw.githubusercontent.com/PHDevHQ/NX-Realtek/e270113056b039a9419cc59a23613ef43a416d8f/.github/workflows/assets/NX-Realtek-logo.svg" alt="NX-Realtek Logo" width="100%">
</p>

Sysmodule para Nintendo Switch (Atmosphère **1.11.1** / Horizon OS **22.1.0**) que habilita adaptadores Ethernet USB **Realtek RTL8152B (`0BDA:8152`)** usando el modo **CDC-ECM** (Configuración USB 2) y exponiendo un adaptador virtual **ASIX AX88772** al módulo `eth` del sistema.

Sin código de RNDIS, CDC-NCM ni tethering de teléfono — únicamente la implementación mínima probada en hardware real:

1. Adquiere `0BDA:8152` vía `usbHsQueryAvailableInterfaces`.
2. Lee la MAC real desde `PLA_IDR (0xC000)` (respaldo: `String[3]`).
3. Cambia el hardware a **Configuración 2** (`SET_CONFIGURATION=2`) y verifica con `GET_CONFIGURATION`.
4. Activa **IF=1 alt=1** con `RAW SET_INTERFACE(0x01, 0x0B, wValue=1, wIndex=1)` para evitar la caché desactualizada de `usb:hs`.
5. Abre Bulk IN (`0x81`, 512 B) y Bulk OUT (`0x02`, 512 B) y envía `SET_ETHERNET_PACKET_FILTER(0x000E)`.
6. Puentear tramas Ethernet crudas con el adaptador virtual AX88772.

- **Title ID propio:** `4200000000000E7C`
- **Servicio de estado:** `nxrtlk`
- **Configuración y logs:** `sdmc:/config/nx-realtek/` (`config.ini`, `log.txt`)

## Compilación automática en GitHub

1. Sube el contenido de esta carpeta a `PHDevHQ/NX-Realtek` (reemplazando el contenido anterior de diagnóstico o creando una rama nueva).
2. En **Actions**, el workflow **Build NX-Realtek Sysmodule** clonará `Atmosphere-libs` (commit `e4100b5`, compatible con FW 22.1.0 y GCC 16), compilará el sysmodule y generará **`nx-realtek-0.1.0.zip`**.
3. Descarga el artifact **`nx-realtek-sysmodule`**.

## Instalación en emuMMC

> **Importante:** Solo un sysmodule puede interceptar `usb:hs` (`mitm.lst`). **Desactiva o quita `NX-Tether` (`4200000000000E7B`)** antes de activar `NX-Realtek` (`4200000000000E7C`), porque ambos declaran `usb:hs`.

1. Extrae `nx-realtek-0.1.0.zip` en la raíz de tu microSD (crea `atmosphere/contents/4200000000000E7C/`).
2. Reinicia la Switch en emuMMC.
3. Conecta tu adaptador RTL8152B (por USB-C OTG o al dock) con el cable Ethernet al router.
4. Ve a **Configuración de la consola → Internet → Configuración de Internet** y verifica la conexión **por cable**.

## Recuperación rápida

Si en algún arranque falla el modo *bridge*, el *crash guard* (`guard.tmp`) baja automáticamente `mode=1` en el siguiente reinicio. También puedes borrar `sdmc:/atmosphere/contents/4200000000000E7C/` para desactivarlo por completo.
