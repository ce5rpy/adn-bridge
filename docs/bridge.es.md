# adn-bridge — configuración y operación

Guía completa para todos los layouts: **YSF ↔ DMR**, **EchoLink ↔ DMR** y
**EchoLink ↔ YSF**.

Compilación / instalación: [README.es.md](../README.es.md) · [README.md](../README.md).
**English:** [bridge.md](bridge.md).

## Resumen

Configure **exactamente dos** `[peer.<nombre>]` habilitados. Secciones globales:
`[aliases]`, `[log]`. Los peers EchoLink eligen su vocoder AMBE inline: un DV3000 /
AMBEServer en `vocoder_host` / `vocoder_port`, o el codec local mbelib-neo
(`vocoder_backend = mbelib`) — ver [Vocoder](#vocoder-en-peerel).

| Layout | Peers | Vocoder |
|--------|-------|---------|
| YSF ↔ DMR | `ysf` + `dmr` | no requerido |
| EchoLink ↔ DMR | `echolink` + `dmr` | obligatorio |
| EchoLink ↔ YSF | `echolink` + `ysf` | obligatorio |
| AllStar/DVSwitch (USRP) ↔ DMR/YSF | `usrp` + `dmr`/`ysf` | obligatorio |

Plantillas en `examples/`:

| Archivo | Layout |
|---------|--------|
| `adn-bridge-ysf-dmr.example.ini` | YSF ↔ DMR |
| `adn-bridge-echolink-dmr.example.ini` | EchoLink ↔ DMR |
| `adn-bridge-echolink-ysf.example.ini` | EchoLink ↔ YSF |
| `adn-bridge-usrp.example.ini` | AllStar/DVSwitch (USRP) ↔ DMR |
| `adn-bridge.example.ini` | Master (YSF+DMR; EchoLink comentado) |

Generador interactivo: `./examples/generate-config.sh` (`--lang es`).

## Arranque rápido

```bash
mkdir -p config
cp examples/adn-bridge-ysf-dmr.example.ini config/adn-bridge.ini
# editar peers, luego:
./adn-bridge -c config/adn-bridge.ini
# instalado: /opt/adn-bridge/adn-bridge -c /opt/adn-bridge/config/adn-bridge.ini
```

Layouts EchoLink:

```bash
cp examples/adn-bridge-echolink-dmr.example.ini config/adn-bridge-el-dmr.ini
cp examples/adn-bridge-echolink-ysf.example.ini config/adn-bridge-el-ysf.ini
```

Varias instancias: un proceso por puente (DGID, TG y `dmrid` distintos), cada
uno con su INI. Pueden compartir el mismo `[aliases] data_dir`.

---

## YSF ↔ DMR

### Requisitos

1. Reflector YSF (host, puerto, DGID).
2. Master DMR con contraseña Homebrew y talkgroup.
3. `callsign` + `dmrid` únicos por instancia.
4. No requiere vocoder AMBE externo.

### Ejemplo

```ini
[peer.fusion]
type = ysf
enabled = true
host = reflector.example.net
port = 42000
callsign = N0CALL
dgid = 1

[peer.master]
type = dmr
enabled = true
callsign = N0CALL
dmrid = 1234567
host = master.example.net
port = 62031
tg = 1234
password = change-me
options = TS2=1234;SINGLE=0;TIMER=60;
```

### Logging

Líneas útiles: `YSF->DMR` / `DMR->YSF` call start/end.

---

## EchoLink ↔ DMR / EchoLink ↔ YSF

### Requisitos

1. Estación EchoLink validada (`CALL-L`, `CALL-R` o conferencia).
2. Vocoder AMBE: DV3000 / AMBEServer vía UDP, o `vocoder_backend = mbelib`.
3. Red — **directo:** UDP **5198–5199** entrante + TCP **5200** al directorio;
   **proxy:** TCP saliente al EchoLink Proxy (puerto **8100** por defecto), sin UDP local.

Al enlazar debería aparecer `linked to … (RTCP SDES)` en el log.

### EchoLink Proxy (detrás de NAT)

```ini
[peer.el]
type = echolink
enabled = true
callsign = N0CALL-L
password = tu-password-directorio
host = *ALGUNACONF*
proxy_server = tu.proxy.ejemplo
proxy_port = 8100
proxy_password = PUBLIC
```

Sin claves `proxy_*` → modo directo (`bind_addr` obligatorio). Con proxy,
busca `echolink: connected to proxy …` / `using proxy …`.

### Vocoder (en `[peer.el]`)

AMBE por hardware (DV3000 / AMBEServer) — en el peer que lo requiere (EchoLink
hoy; D-Star etc. después). Claves obligatorias:

```ini
[peer.el]
type = echolink
...
vocoder_host = 127.0.0.1
vocoder_port = 2460
# vocoder_log_level = INFO   # opcional; sobrescribe [log] del canal vocoder
```

`vocoder_port` por defecto **2460** si se omite; `vocoder_host` es obligatorio.

Sin vocoder accesible no hay voz entre EchoLink y DMR/YSF.

#### Codec local: mbelib-neo

```ini
[peer.el]
type = echolink
...
vocoder_backend = mbelib   # sin vocoder_host / vocoder_port
```

El encoder y el decoder AMBE+2 de [mbelib-neo](https://github.com/arancormonk/mbelib-neo)
corren dentro del bridge: no hace falta un proceso AMBEServer ni un ida y vuelta UDP.
Cada peer tiene su propio estado de codec. Ponerlo junto con `vocoder_host` es un
error de configuración.

**No** viene en la compilación por defecto: mbelib-neo no tiene resuelto el tema de
patentes de AMBE+2, así que los binarios publicados no lo incluyen. Se compila a mano
con `WITH_MBELIB=1` (requiere mbelib-neo ≥ 2.6.12 instalado, que se encuentra con
`pkg-config libmbe-neo`; `make clean` al cambiar la opción). Un binario sin él
rechaza `vocoder_backend = mbelib` al arrancar.

| Medido contra md380-emu (AMBE+2 de DVSI) | mbelib-neo |
|---|---|
| Decode de tráfico DMR: nivel de salida | igual (±0,1 dB) |
| Encode, reproducido por un decoder DVSI | mismo nivel (±1 dB), distancia espectral a la entrada comparable |
| Retardo encode + decode | ~20 ms (md380-emu: ~45 ms) |
| CPU por trama de 20 ms (x86-64) | encode ~75 µs, decode ~22 µs; sin ida y vuelta por red |

### Checklist de log (EchoLink → DMR/YSF)

| Paso | Texto en el log | Significado |
|------|-----------------|-------------|
| 0 | `connected to proxy` / `using proxy` | Modo proxy — TCP OK |
| 1 | `directory login OK` | Login al directorio OK |
| 2 | `connecting to …` | IP de `host` resuelta |
| 3 | `linked to … (RTCP SDES)` | Enlazado (solo control) |
| 4 | `RTP RX` o `EL audio rms=` | Llega audio EchoLink |
| 5 | `EL->DMR call start` / `EL->YSF call start` | Llamada hacia radio |
| 6 | `vocoder ENC` / `vocoder ready at` | Vocoder hardware activo |
| 7 | `EL->DMR call end` / `EL->YSF call end` | Fin de llamada |

Inverso: `DMR->EL call start` / `YSF->EL call start`, luego `vocoder DEC`.

`linked to …` sin `RTP RX` / `call start` = enlazado en silencio (nadie TX en
ese nodo/conferencia).

Filtrar en vivo:

```bash
./adn-bridge -c tu.ini 2>&1 | grep -E 'linked|RTP|EL audio|EL->|YSF->EL|DMR->EL|vocoder|call start|call end'
```

## AllStar / DVSwitch (USRP) ↔ DMR / USRP ↔ YSF

USRP es el enlace de audio por UDP de `chan_usrp` (AllStar) y de
`Analog_Bridge` (DVSwitch): una cabecera de 32 bytes (orden de red: `USRP`,
seq, memory, keyup, talkgroup, type, mpxid, reserved) y 160 muestras PCM de
8 kHz, 16 bits con signo, little-endian (20 ms). Es un tipo de peer propio
(`type = usrp`, `peer_usrp.c`); como EchoLink y ALSA, cruza a DMR/YSF por el
camino común PCM ↔ AMBE, así que necesita vocoder.

```ini
[peer.allstar]
type = usrp
enabled = true
listen = 127.0.0.1:34001                  ; el puente escucha aquí
remote = 127.0.0.1:32001                  ; y envía aquí (PTT = bit keyup)
vocoder_backend = mbelib                  ; o vocoder_host/vocoder_port
```

Lado AllStar (`rpt.conf`): `rxchannel = USRP/127.0.0.1:34001:32001`.

- Entrada: los paquetes de voz con `keyup = 1` son audio al aire; un paquete
  con `keyup = 0` (o la falta de paquetes) termina la llamada tras la espera
  habitual.
- Salida: un paquete por cada 160 muestras con `keyup = 1`; al terminar la
  llamada (y, por seguridad, tras 300 ms sin audio) un paquete con
  `keyup = 0` suelta el PTT del otro extremo.
- Por ahora se ignoran los paquetes de texto/metadatos TLV (type 2).
- Con `[peer.dmr] source_id` este audio sale con un ID DMR de pasarela o de
  sistema, mientras `dmrid` sigue siendo el ID de login.

Claves: `listen`, `remote`, `gain` (0 < gain <= 4, por defecto 1.0), `vocoder_backend` / `vocoder_host` / `vocoder_port`, `vocoder_log_level`, `log_level`.

Plantilla: `examples/adn-bridge-usrp.example.ini`.

---

## Referencia de peers

### Claves comunes (todos los `[peer.*]`)

| Clave | Obligatoria | Descripción |
|-------|-------------|-------------|
| `type` | sí | `dmr`, `ysf`, `echolink` (alias `el`), `alsa` o `usrp` |
| `enabled` | no | Por defecto **true** |
| `log_level` | no | Sobrescribe `[log] level` del canal del peer |

### `type = ysf`

| Clave | Obligatoria | Descripción |
|-------|-------------|-------------|
| `host` / `port` | sí | Reflector (puerto habitual `42000`) |
| `callsign` | sí | Indicativo gateway en el reflector |
| `dgid` | sí | Sala 0–99 |

### `type = dmr`

| Clave | Obligatoria | Descripción |
|-------|-------------|-------------|
| `callsign` | sí | Indicativo del puente (monitor) |
| `dmrid` | sí | ID DMR único por proceso |
| `host` / `port` | sí | Master DMR |
| `tg` | sí | Talkgroup de voz (TX siempre **TS2**) |
| `password` | sí | Contraseña peer Homebrew |
| `options` | no | Cadena RPTO; omitir/vacío = sin RPTO (típico en XLX) |
| `location` / `description` | no | Texto en el monitor |
| `clear_dynamic_tg` | no | Ver abajo |
| `source_id` | no | ID DMR de origen para el audio de peers PCM (ALSA/USRP/EchoLink) cuyo interlocutor no tiene ID propio, y para el PTT de conexión; por defecto `dmrid`. Lo aplica solo el adaptador DMR. Permite entrar con un ID de hotspot o repetidor y transmitir con un ID de pasarela o de sistema |

**`clear_dynamic_tg`** — opcional, **por defecto desactivado** (omitir la clave
o `= 0`).

- `1` — al login DMR: PTT silencio a **TG 4000** primero (quita TGs dinámicos
  residuales del peer), luego PTT de conexión a `tg`.
- Recomendado en masters ADN con TGs dinámicos; omitir en XLX y masters sin
  OPTIONS/RPTO.

Frecuencias RX/TX en cero en RPTC → el monitor muestra N/A (normal en puentes
software).

### `type = echolink`

| Clave | Obligatoria | Descripción |
|-------|-------------|-------------|
| `callsign` | sí | Tu estación EchoLink |
| `password` | sí | Contraseña del directorio |
| `bind_addr` | sí* | IP local UDP 5198/5199 (*no si hay `proxy_server`) |
| `host` | sí | Nodo o `*CONF*` a enlazar |
| `qth` / `email` | no | Metadatos del directorio |
| `directory_servers` | no | Por defecto: `serverN.echolink.org` públicos |
| `login_interval` | no | Por defecto **360** s |
| `station_list_interval` | no | Por defecto **600** s |
| `gain` | no | Escala PCM EchoLink → DMR/YSF antes del AMBE; defecto **1.0**;
  sugerido **0.5** en EchoLink↔YSF, **1.0** en EchoLink↔DMR; rango **0**–**4** |
| `vocoder_backend` | no | `remote` (defecto: DV3000 / AMBEServer) o `mbelib` (compilación con `WITH_MBELIB=1`) |
| `vocoder_host` | sí* | Host del servidor AMBE (DV3000 / AMBEServer) (*no con `vocoder_backend = mbelib`) |
| `vocoder_port` | sí* | Habitualmente `2460` (*defecto **2460** si se omite la clave) |
| `vocoder_log_level` | no | Sobrescribe `[log]` del canal vocoder |
| `proxy_server` / `proxy_port` / `proxy_password` | no | EchoLink Proxy (puerto **8100**, password **PUBLIC**) |

Puertos **5198 / 5199 / 5200** fijos en código (no son claves INI).

---

## `[aliases]`

Opcional; recomendable para indicativo / ID DMR correctos.

- Archivos en `data_dir` (por defecto `./data`), mismo modelo que `ALIASES` de adn-server.
- Varios procesos pueden compartir un `data_dir`.

**Reglas de identidad:**

- **DMR → YSF:** busca ID en `subscriber_ids.json`; si falta, envía el número.
- **YSF → DMR:** quita sufijo tras `-` o `/`, busca; si no está, `callsign` + `dmrid` del puente.
- **YSF → YSF:** el indicativo pasa tal cual llega, sin validarlo contra la base de suscriptores: uno desconocido igual llega a los otros peers YSF. Hacia DMR, EchoLink y ALSA no cambia nada (sin ID DMR y sin `dmrid` del puente como respaldo, no toman la llamada).
- **EchoLink → DMR/YSF:** nombre del locutor vía RTCP SDES; ID DMR vía alias.

---

## `[log]`

`level = INFO` en uso normal. `log_level = DEBUG` en el peer al depurar.

Ejemplo (EchoLink ↔ DMR):

```ini
[log]
level = INFO

[peer.el]
log_level = DEBUG

[peer.master]
log_level = DEBUG
```

Formato de línea — siempre `LEVEL/canal: mensaje`, con un timestamp opcional
al inicio:

```text
INFO/echolink: echolink: linked to *REDCHILE* (RTCP SDES)
2026-07-17 14:33:59,754 INFO/echolink: echolink: linked to *REDCHILE* (RTCP SDES)
```

### Salidas (`handlers=`)

`[log]` también acepta `handlers=` (lista separada por comas) para elegir
adónde van las líneas y si llevan timestamp:

| Token | Destino | Timestamp |
|-------|---------|-----------|
| `console` | stderr | no |
| `console-timed` | stderr | sí |
| `file` | ruta de `file=` | no |
| `file-timed` | ruta de `file=` | sí |
| `null` | — | (silencia ambas salidas) |

```ini
[log]
level = INFO
handlers = console,file-timed
file = /var/log/adn-bridge/adn-bridge.log
```

**Si se omite `handlers=`**, adn-bridge auto-detecta: sin timestamp cuando
`stderr` es el journal de systemd (`JOURNAL_STREAM` seteado — journalctl ya
marca cada línea, así que el timestamp propio sería redundante), con
timestamp cuando `stderr` es una terminal interactiva. Corriendo bajo systemd
no hace falta configurar nada; corriendo manualmente
(`./adn-bridge -c config.ini`) igual se ve el timestamp. Si redirigís stderr
a un archivo vos mismo sin terminal (`./adn-bridge ... >> out.log 2>&1`), eso
no es ni journal ni TTY, así que la auto-detección elige sin timestamp — poné
`handlers = console-timed` explícito si lo querés en ese caso.

**Rotación de logs**: con un handler `file`/`file-timed` configurado, mandale
`SIGUSR2` al proceso para que reabra el archivo en la misma ruta (sin
reiniciar, sin perder líneas) — esto es lo que debe hacer un script
`postrotate` de logrotate:

```text
/var/log/adn-bridge/*.log {
    weekly
    rotate 4
    compress
    delaycompress
    missingok
    notifempty
    postrotate
        systemctl kill -s USR2 adn-bridge@redchile.service
    endscript
}
```

Con systemd: `journalctl -u adn-bridge@instancia -f`.

---

## Diagnóstico

### YSF ↔ DMR

| Síntoma | Revisar |
|---------|---------|
| Sin audio en ningún sentido | ¿DMR conectado? ¿YSF enlazado? logs DEBUG `call_active` |
| ID de locutor incorrecto | `[aliases]` data_dir y `subscriber_ids.json` |
| Solo PTT de conexión DMR | `tg`, `password`, `options` / tipo de master |

### Layouts EchoLink

| Falta en el log | Revisar |
|-----------------|---------|
| `connected to proxy` | `proxy_server`, puerto, password, TCP saliente |
| `directory login OK` | `callsign`/`password`, TCP 5200 o proxy |
| `station list: … not found` | ortografía de `host` / presencia en directorio |
| Solo `linked to …` | UDP/NAT o proxy; nadie TX en la conferencia |
| `vocoder ENC timeout` | `[peer.el] vocoder_host`/`vocoder_port`, hardware AMBE |
| `vocoder_backend = mbelib needs a build with WITH_MBELIB=1` | Recompilar con `WITH_MBELIB=1` (requiere mbelib-neo, ver [Codec local](#codec-local-mbelib-neo)) |
| `call start` pero silencio en DMR/YSF | `tg`/password del peer o host/DGID YSF |

---

## Notas

- Half-duplex: una dirección de ingress activa a la vez.
- Distribución solo fuente; rutas EchoLink usan vocoder AMBE externo.
