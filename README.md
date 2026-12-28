# NX-Realtek Probe (v0.1.0)

Aplicación homebrew `.nro` mínima (solo `libnx`, **no es un sysmodule**) para diagnosticar en hardware real un adaptador Ethernet USB **Realtek RTL8152B (`0BDA:8152`)** sobre Nintendo Switch / Horizon OS.

Ejecuta automáticamente **ambas pruebas** y guarda un registro completo en la microSD:

1. **Plan B — Configuración 1 (Realtek nativo, `FF/FF/00`):**
   - Lee registros OCP de solo lectura (`PLA_IDR` para MAC, `PLA_PHYSTATUS` para estado de enlace, `PLA_RCR`, `PLA_TCR0`) vía `RTL8152_REQ_GET_REGS (0x05)`.
   - Intenta abrir los endpoints reales declarados por `usb:hs` (`0x81`, `0x02`, `0x83`).
2. **Plan A — Configuración 2 (CDC-ECM, `02/06/00` + `0A/00/00`):**
   - Envía `SET_CONFIGURATION` (`bmRequestType=0x00, bRequest=0x09, wValue=2`).
   - Re-lee `GET_CONFIGURATION` (`0x80, 0x08`) para verificar si el hardware cambió a `2`.
   - Comprueba cómo responde `usb:hs` a `GetInterface`, `GetAlternateInterface(1)` y `SetInterface(1)`.
   - Intenta abrir endpoints `0x81` (Bulk IN 512 B), `0x02` (Bulk OUT 512 B) y `0x83` (Interrupt IN 16 B).
   - Prueba `SET_ETHERNET_PACKET_FILTER` (`0x21, 0x43, wValue=0x000E`).
   - Hace una lectura asíncrona con timeout (1000 ms) en `0x83` y `0x81`.
   - Verifica si `usbHsQueryAllInterfaces` actualizó la caché o sigue reportando la Configuración 1.
   - Restaura `SET_CONFIGURATION = 1` al terminar.

## Cómo compilar en GitHub (sin instalar devkitPro)

1. Crea un repositorio nuevo en GitHub (público o privado).
2. Sube el contenido de esta carpeta preservando `.github/workflows/build.yml`, `source/main.c` y `Makefile`.
3. Ve a la pestaña **Actions** → selecciona el workflow **Build NX-Realtek Probe**.
4. Cuando termine en verde, descarga el artifact **`nx-realtek-probe-nro`**.
5. Extrae `nx-realtek-probe.nro` y cópialo a `sdmc:/switch/nx-realtek-probe/nx-realtek-probe.nro`.

## Cómo ejecutar en Switch

1. Conecta el adaptador RTL8152B (`0BDA:8152`) al dock o vía OTG.
2. Abre **Homebrew Menu** (recomendado: modo *title takeover* manteniendo `R` sobre un juego) y ejecuta **NX-Realtek Probe**.
3. Controles:
   - **`A`**: Ejecutar todas las pruebas automáticamente (Plan B + Plan A) y guardar log.
   - **`X`**: Re-escanear bus USB.
   - **`Y`**: Restaurar `SET_CONFIGURATION = 1`.
   - **`+`**: Salir.
4. Al terminar, recoge el log desde:
   - `sdmc:/switch/nx-realtek-probe/latest.log` (copia del último run)
   - `sdmc:/switch/nx-realtek-probe/probe_YYYYMMDD_HHMMSS.log` (histórico)
