<div align="center">

<img src="docs/images/banner.png" alt="PSCordia — Cliente nativo de Discord en C++17 para PS4 (GoldHEN)" width="100%" />

**Cliente nativo de Discord en C/C++17 para PlayStation 4 con GoldHEN**  
*Voz DAVE E2EE en segundo plano dentro de juegos (FW 9.00–12.52+) · UI 1080p de 4 columnas · 5 Temas en vivo · Watch Stream 720p30 · Rich Presence de 25K+ juegos*

[![Plataforma](https://img.shields.io/badge/Plataforma-PS4%20FW%209.00--12.52%2B%20%2F%20GoldHEN-003087?logo=playstation)](https://github.com/sedsujim/PSCordia)
[![PKG-Zone](https://img.shields.io/badge/PKG--Zone-4.4K%2B%20Descargas-23A55A)](https://pkg-zone.com/details/PSCD00001)
[![Voz](https://img.shields.io/badge/Voz-DAVE%20E2EE%20%2B%20libopus-5865F2?logo=discord)](docs/DESIGN.md)
[![Licencia: MIT](https://img.shields.io/badge/Licencia-MIT-green.svg)](LICENSE)

[Descargar última versión](https://github.com/sedsujim/PSCordia/releases/latest) · [Tienda PKG-Zone](https://pkg-zone.com/details/PSCD00001) · [🇺🇸 Read in English](README.md) · [Diseño Técnico](docs/DESIGN.md) · [Seguridad](SECURITY.md)

<br />

<img src="docs/images/tour.gif" alt="Tour de PSCordia v1.6.0: chat de 4 columnas, cambio de temas en vivo, Voice Stage Grid y login por correo o QR Wi-Fi" width="860" />

<sub>*Capturas y tour generados directamente por el renderizador nativo SDL2 de PSCordia con una cuenta demo inventada (sin datos personales).*</sub>

</div>

| Chat y Barra de Miembros | Voice Stage Grid 1080p |
| :---: | :---: |
| ![Chat de 4 columnas con citas, bloques de código, usuarios en VC y panel de miembros](docs/images/chat.png) | ![Voice Stage Grid 3x2 con aros animados al hablar y volumen por usuario](docs/images/voice.png) |
| **5 Temas en Vivo y Probador de Audio** | **Login Directo (Correo/2FA) y QR Wi-Fi** |
| ![Ajustes con selector de temas PS4 Blue y puerto de audio en vivo](docs/images/settings.png) | ![Modal dual de inicio de sesión con Correo/Contraseña y QR Wi-Fi sin CAPTCHA](docs/images/login.png) |

---

## ¿Por qué PSCordia?

En PlayStation 4 (Orbis OS), al abrir un juego retail la consola cierra o suspende la app anterior (`eboot.bin`). **PSCordia** mantiene tu llamada activa **en FW 9.00, 9.60, 10.01, 11.00 y 12.52+** (sin offsets dependientes de un solo firmware ni dejar BinLoader abierto) usando una **arquitectura de doble proceso**:

1. **`PSCD00002` — Daemon de sistema en segundo plano (`pscordiad.self`):** incluido dentro del mismo `.pkg` e instalable en 1 clic desde **`[L3] Ajustes`** (con GoldHEN FTP activo).
2. **`PSCD00001` — Interfaz SDL2 1080p (`PSCordia-DAVE.pkg`):** también funciona sola en **Modo Embebido** directo desde PKG-Zone sin escribir nada en `/system`.

---

## Novedades (v1.6.0)

- **UI moderna de 4 columnas + 5 temas en vivo:** iconos vectoriales nítidos (bocina, `#`, micrófono y engranaje), categorías `CANALES DE TEXTO` / `CANALES DE VOZ`, usuarios conectados mostrados debajo del VC, citas (`>`), bloques de código redondeados, barra lateral de miembros y 5 temas cambiables al instante: **Discord Dark**, **Midnight OLED**, **Azul PlayStation**, **Menta Esmeralda** y **Carmesí Obsidiana**.
- **Audio PS4 mejorado + tono de prueba:** puerto por defecto `PERSONAL` (`MIX_TO_MAIN` para TV/HDMI y audífonos), cambio en vivo con **pitido de prueba de 250ms** en `[L3] Ajustes`, y fix de transición/downgrade DAVE (`OP 21`/`OP 22`).
- **Voice Stage Grid 3×2 y Watch Streams 720p30:** volumen local (`0%–200%`), mute por persona, barras **TX / RX** y reproducción de streams H.264 con FFmpeg.
- **Login sin FTP:** Correo + Contraseña (+ 2FA) directo en PS4 o **QR Wi-Fi** (`[R3]`) desde tu teléfono/PC.
- **Rich Presence universal:** índice de **25,577 juegos** detectables de Discord usando **< 1 KB de RAM**.

---

## Instalación (PKG Todo-en-Uno)

1. Instala **`PSCordia-DAVE.pkg`** desde **[PKG-Zone / Homebrew Store](https://pkg-zone.com/details/PSCD00001)** o desde [GitHub Releases](https://github.com/sedsujim/PSCordia/releases/latest) con **GoldHEN -> Package Installer**.
2. Abre **PSCordia** y pulsa **`[R3]`** para iniciar sesión con tu correo/contraseña o con el **QR Wi-Fi**.
3. *(Opcional — voz dentro de juegos)* Activa el FTP de GoldHEN, entra a **`[L3] Ajustes` -> Daemon 2do Plano (`PSCD00002`) -> `[X]`**, y reinicia la PS4 una vez.

---

## Aviso & Nota sobre IA

- **ToS de Discord:** automatizar una cuenta personal va contra los ToS de Discord; usa una **cuenta secundaria** bajo tu propio criterio (también admite bots). Tu contraseña nunca se guarda en disco — revisa [`SECURITY.md`](SECURITY.md).
- **Nota sobre IA:** para ser 100% transparentes, PSCordia se construyó con mucha asistencia de IA. Armar un cliente nativo C++17 para PS4, daemon de sistema, FFmpeg y cross-compilar OpenSSL 3 + mlspp + libdave para OpenOrbis solo me habría tomado meses. Lo único que no hice con IA fue el logo. Cada release se prueba en PS4 real y el código es MIT abierto.

## Licencia

Bajo [Licencia MIT](LICENSE).
