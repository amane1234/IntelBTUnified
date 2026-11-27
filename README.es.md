# IntelBTUnified

**Un solo kext para el Bluetooth Intel en Hackintosh.** Sustituye a `IntelBluetoothFirmware` + `IntelBTPatcher` + `BlueToolFixup`
(plugin de Lilu + driver de carga de firmware en el mismo bundle). Solo macOS 12 (Monterey) o posterior, Intel/x86_64, OpenCore.

[English](README.md) · **Español**

## Estado

| | |
|---|---|
| Probado | **Intel AX210** (USB `8087:0032`), macOS 26.7 (Tahoe), Core i7‑6700T, OpenCore, Lilu 1.7.3. Carga el firmware, conecta y reproduce audio A2DP (auriculares clásicos). |
| Sin probar | El resto de chips de `devices.txt`, macOS 12 – 25, y dispositivos BLE (el parche de dirección aleatoria solo se nota con BLE). |
| Sin confirmar | Los mensajes de kernel de los parches (`ibtp`, `btlfx`): el buffer de `dmesg` los había perdido cuando se miró. |

Úsalo bajo tu responsabilidad: es código de kernel sin firmar. Conserva los kexts originales para poder volver atrás.

## Chips soportados

La lista sale de [`devices.txt`](devices.txt) y es la única fuente de verdad (genera la tabla del driver y las personalidades del `Info.plist`).
IDs de producto con vendor `0x8087`: `0025` `0026` `0029` `0032` `0033` `0035` `0036` `0038` `07dc` `0a2a` `0a2b` `0aa7` `0aaa`.
Un ID que no esté en la tabla se rechaza en vez de tratarse como Gen2 en silencio. Para añadir un chip: una línea en `devices.txt`
(y su firmware en `fw/` si hace falta) y recompilar. En la práctica, solo se ha ejercitado el camino de Gen3 (AX210).

## Instalación (OpenCore)

1. Descarga el zip de [Releases](../../releases) (o compílalo, ver abajo): `…-AX210.zip` lleva solo el firmware del AX210/AX211
   (≈0,6 MB); `…-full.zip` lleva todos los firmwares (≈11 MB).
2. Copia `IntelBTUnified.kext` a `EFI/OC/Kexts/`.
3. En `config.plist` → `Kernel → Add`: **quita `IntelBluetoothFirmware`, `IntelBTPatcher` y `BlueToolFixup`** y añade este **después de Lilu**.
   Cargarlos a la vez aplicaría los parches dos veces.
4. Reinicia y comprueba:
   - `ioreg -rc IntelBluetoothFirmware | grep fw_name` → `ibt-0041-0041.sfi` en un AX210 (`(already running)` si el chip conservó el
     firmware tras un reinicio sin cortar la alimentación; es normal).
   - `system_profiler SPBluetoothDataType` → `State: On`.
   - `ioreg -c IntelBTUnified -r` → el plugin de Lilu está activo (`VersionInfo`).

### Boot-args

| Argumento | Efecto |
|---|---|
| `-ibtoff` | Desactiva el plugin (parches). También valen `-ibtcompatoff` y `-btlfxoff`. |
| `-ibtupatchoff` | Desactiva solo la parte IntelBTPatcher (el hook HCI que envía la dirección BLE aleatoria). Necesario con el `BTLEAdvFixup` de ForbiddenItlwm (ver abajo). |
| `-ibtubluetooloff` | Desactiva solo la parte BlueToolFixup (los parches de `BlueTool`/`bluetoothd` y el desalojo antes del pagein). En macOS 12+ el Bluetooth de terceros no funciona sin esos parches: úsalo solo para diagnóstico o si otro kext los aplica. |
| `-ibtdbg` | Log de depuración (`-ibtcompatdbg`, `-btlfxdbg`). |
| `-ibtbeta` | Permite macOS más nuevo que el máximo declarado (`-ibtcompatbeta`, `-btlfxbeta`). |
| `-btlfxboardid` | Parchea el board‑id en `BlueTool`/`bluetoothd` (macOS 14+). |
| `-btlfxallowanyaddr` | Salta el chequeo de «dirección igual a la del módulo interno» (macOS 12.4+). |
| `-btlfxnvramcheck` | Salta el chequeo de NVRAM del controlador interno (macOS 14 o anterior). |
| `-btlfxa2dpcheck` | Salta la comprobación del reloj BT en la reconexión Fast-Connect de A2DP: "conectado pero sin sonido" con AirPods y otros auriculares W1/H1/H2 (macOS 12+, desactivado por defecto). |
| `-btlfxadvsets` | Permite a `bluetoothd` usar conjuntos de anuncio LE de Bluetooth 5.0, escaneo y conexión extendidos (descubrimiento de AirDrop/Continuity). Hecho para el `bluetoothd` de macOS 26.4.1 (25E253) y solo se aplica en 26.4.x; `-btlfxadvsetsforce` lo aplica en otras, solo tras comprobar que los seis parches siguen coincidiendo (`sites` = 1, ver abajo). Necesita un controlador Bluetooth 5.0+. No combinar con `-btleadv` de ForbiddenItlwm. |
| `-ibtnoevict` | No desaloja las páginas parcheadas antes de un pagein (ver abajo). Solo para diagnóstico: vuelve el bucle de crashes de `bluetoothd`. |

### Con ForbiddenItlwm (AirDrop)

El `BTLEAdvFixup.kext` de [ForbiddenItlwm](https://github.com/retropineaple/ForbiddenItlwm) engancha la misma función que la parte
IntelBTPatcher (`IOUSBHostDevice::deviceRequest`), y Lilu entra en pánico si dos plugins enganchan la misma función. Para usar los dos:

- Añade `-ibtupatchoff`: `BTLEAdvFixup` se encarga de lo que hacía esa parte. Añade también los flags del propio ForbiddenItlwm
  (`-btleadv`, `-itlawdl…`, ver su [BOOT-FLAGS](https://github.com/retropineaple/ForbiddenItlwm/blob/main/docs/BOOT-FLAGS.md)).
- En `Kernel → Add`, pon `IntelBTUnified.kext` antes de `BTLEAdvFixup.kext`. `BTLEAdvFixup` tiene que cargarse después de los
  parches de BlueToolFixup, que aplica este kext.
- Tras reiniciar, `ioreg -l -w0 -d1 | grep '"BTLEAdvHookRouted'` tiene que dar `1`.
- Antes de actualizar macOS, arranca una vez sin `-btleadv`. Si aun así la actualización falla, desactiva también `BTLEAdvFixup` y
  añade `-ibtubluetooloff` durante la actualización (la guía de ForbiddenItlwm pide lo mismo con `BlueToolFixup`).

Probado con un Intel AX210, macOS 26.7.3 (Tahoe), ForbiddenItlwm 0.6.0-beta.4 y BTLEAdvFixup 0.9.4: arranca sin panic, los hooks
de `BTLEAdvFixup` están activos, `awdl0` está levantada y el Bluetooth encendido. Otro usuario informa de que le funciona con un AX210
([#2](https://github.com/laguillo/IntelBTUnified/pull/2#issuecomment-7117792255)). La estabilidad a largo plazo aún no está
confirmada: cada kext esquiva a su manera el bucle de crashes de APFS que se describe más abajo (este desaloja páginas antes del
pagein, `BTLEAdvFixup` engancha `apfs_vnop_verify`), y los dos están activos a la vez. La guía de ForbiddenItlwm solo da soporte a
`IntelBluetoothFirmware` + `BlueToolFixup` + `BTLEAdvFixup`.

### Ver los logs del kernel

Los mensajes del kext no salen en `log show`; solo en `sudo dmesg`. El buffer por defecto (128 KB) se llena enseguida; añade el
boot-arg `msgbuf=1048576`. Busca `ibt`, `ibtp`, `btlfx` e `IntelFirmware`. La línea `start (IntelBTPatcher=1 BlueToolFixup=1)`
indica qué partes están activas. Deberías ver `ibtp: routed __ZN15IOUSBHostDevice13deviceRequest…` (salvo con `-ibtupatchoff`)
y líneas `btlfx: patched /usr/sbin/bluetoothd: … at 0x…`, una por parche y sitio (salvo con `-ibtubluetooloff`).

`ioreg -r -c IntelBTUnified -d1 | grep btlfx-patched` lista cada parche de `bluetoothd`/`BlueTool` activo en este arranque con
`applied` (cuántas veces se escribió, relecturas de página incluidas) y `sites` (en cuántos sitios distintos del binario coincidió).
`sites` debe ser 1 para `-btlfxa2dpcheck` y cada parche de `-btlfxadvsets`: 0 significa que el patrón no coincide con esta versión de
macOS, más de 1 que también tocó código ajeno.

## Compilar

Solo hacen falta las **Command Line Tools** (sin Xcode), `git`, `python3` y `make`.

```sh
make deps                          # clona MacKernelSDK y Lilu (commits fijados en el Makefile) en deps/
make FW="ibt-0041-*"               # solo firmware AX210/AX211 → build/IntelBTUnified.kext
make clean; make                   # todos los firmwares
make DEBUG=1                       # con DBGLOG
make dist                          # genera dist/IntelBTUnified-<versión>-{AX210,full}.zip
```

Haz `make clean` al cambiar `FW`. Para elegir otro firmware, `FW` acepta patrones glob separados por espacios
(`ls fw/` muestra los ficheros; el nombre `ibt-XXXX-YYYY` sale del log: `Found device firmware …`).

## Qué cambia respecto a los originales

- **Parche HCI (IntelBTPatcher):** solo actúa sobre comandos HCI de controladores Intel de `devices.txt` (antes inspeccionaba las
  peticiones de *cualquier* dispositivo USB); la dirección aleatoria BLE se genera por arranque (antes era una constante igual en todas
  las máquinas); se validan longitudes (underflow en `wLength - 3`); sin fuga del descriptor; eliminado el soporte de macOS ≤ 11. La
  dirección solo se envía cuando un escaneo (normal o extendido) usa dirección propia aleatoria y el host no ha puesto una, una vez por
  dispositivo hasta el siguiente `HCI_Reset` o reposo, bajo un lock. Los comandos del host solo se rechazan hasta que se carga el
  firmware de un dispositivo recién conectado; el tráfico de reposo y reactivación pasa intacto (un controlador que pierde la
  alimentación se reenumera y se vuelve a cargar).
- **Parches de `bluetoothd`/`BlueTool` (BlueToolFixup):** los mismos, y cada uno deja una línea en el log la primera vez que se aplica
  en un sitio, de modo que un patrón que deje de coincidir tras actualizar macOS se nota en lugar de fallar en silencio; la propiedad
  `btlfx-patched` los cuenta. `-btlfxallowanyaddr` sobrescribía con ceros el desplazamiento del `call` que enmascara (sin máscara de
  sustitución). Los parches opcionales `-btlfxa2dpcheck` y `-btlfxadvsets` vienen de
  [BlueToolFixup-FixA2DP-BLE](https://github.com/amane1234/BlueToolFixup-FixA2DP-BLE).
- **Bucle de crashes de `bluetoothd` (el Bluetooth se enciende y apaga solo):** los parches se escriben en la caché de páginas del
  archivo, y `bluetoothd`/`BlueTool` están comprimidos en el volumen de sistema sellado en bloques de 64 KB cuyo hash APFS comprueba
  en cada pagein. Con una página parcheada en memoria y una vecina del mismo bloque desalojada, el pagein falla
  (`compressed data hash mismatch`), `bluetoothd` muere con `SIGBUS` y launchd lo reinicia una y otra vez. El BlueToolFixup original
  tiene el mismo problema. Ahora el kext engancha `vnode_pagein` y antes desaloja las páginas parcheadas del bloque; se vuelven a leer
  y a parchear cuando se usan.
- **Driver de firmware:** fuga de un `IOMemoryDescriptor` en cada escritura bulk correcta; caminos de error de `start()` (PMstop, cierre
  del dispositivo, `stop(this)` incorrecto); referencia perdida en `fw_name`; generación del chip según `devices.txt`; el tamaño del
  firmware descomprimido se guarda al empaquetar en vez de suponer 4×; se quita el `_start`/`_stop` propio, que pisaba los de `libkmod`.
  Los eventos HCI se emparejan con el comando por opcode y estado, las notificaciones del fabricante por subevento, y una lectura de
  interrupción que vence espera a su completion abortada. Una descarga de firmware fallida tras el "reset al bootloader" hace fallar la
  configuración (antes devolvía éxito mientras el chip se reenumeraba); el dispositivo se cierra antes de publicar `FirmwareLoaded`;
  `fw_name` es correcto en chips Gen2 (la clase Gen3 lo ocultaba); comprobación de límites al leer firmware, DDC y TLV (un DDC de
  longitud 255 entraba en bucle infinito y desbordaba el búfer del comando). El estado ON del driver acepta `kIOPMLowPower` del
  dispositivo USB, así que el controlador puede suspenderse por inactividad (mantenía el paquete de la CPU en PC3). Se admite BlazarU
  (hw_variant `0x1d`) con su firmware `ibt-0093-0041`. Estas dos cosas vienen de
  [amane1234/IntelBluetoothFirmware](https://github.com/amane1234/IntelBluetoothFirmware).
- **Empaquetado:** un solo bundle y un solo `Info.plist` generado; compilación reproducible sin Xcode.

## Estructura

```
devices.txt           tabla de chips (fuente de verdad)
src/IntelBTUnified.cpp  plugin de Lilu: parche HCI + parches de bluetoothd/BlueTool
src/driver/           driver IOKit y protocolo Intel (Gen1/2/3), derivado de IntelBluetoothFirmware
fw/                   firmwares .sfi/.ddc (Linux linux-firmware, licencia en licenses/)
scripts/              generadores de Devices.h, Info.plist, FwBinary.cpp y kmod_info
Makefile              compilación con clang + MacKernelSDK + cabeceras de Lilu
```

## Créditos y licencia

- [IntelBluetoothFirmware / IntelBTPatcher](https://github.com/OpenIntelWireless/IntelBluetoothFirmware) — zxystd y OpenIntelWireless (GPL‑3.0).
- [BlueToolFixup](https://github.com/acidanthera/BrcmPatchRAM) — Dhinak G y acidanthera.
- [Lilu](https://github.com/acidanthera/Lilu) y [MacKernelSDK](https://github.com/acidanthera/MacKernelSDK) — acidanthera.
- Firmwares Intel: redistribuibles bajo [`licenses/iwlwifi-firmware.txt`](licenses/iwlwifi-firmware.txt).

Este proyecto se distribuye bajo **GPL‑3.0‑only** ([`LICENSE`](LICENSE)), heredada de los proyectos originales.
Cada fichero fuente conserva su cabecera de autoría original.
