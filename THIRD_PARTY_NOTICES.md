# Third-Party Notices

TG HELPER uses the following major open-source projects. Each project remains
under its own license; this file is a notice index, not a replacement for the
license text shipped by each package.

## Runtime / UI

| Project | License | Usage |
| --- | --- | --- |
| Flask | BSD-3-Clause | Web API server |
| Werkzeug | BSD-3-Clause | Flask WSGI toolkit |
| pywebview | BSD-3-Clause | Desktop WebView host |
| Python | PSF-2.0 | Runtime |

## AI / Networking

| Project | License | Usage |
| --- | --- | --- |
| OpenAI Python SDK | Apache-2.0 | OpenAI-compatible model calls |
| requests | Apache-2.0 | HTTP client |
| websocket-client / websockets | Apache-2.0 / BSD-3-Clause | QQ / OneBot / realtime links |
| PyYAML | MIT | YAML configuration |
| Playwright (Python) | Apache-2.0 | Browser automation |
| yt-dlp | Unlicense | Media download |
| edge-tts | GPL-3.0 | TTS (optional; install/use separately) |

## Documents / Media

| Project | License | Usage |
| --- | --- | --- |
| Pillow | HPND | Image processing |
| beautifulsoup4 | MIT | HTML extraction |
| lxml | BSD-3-Clause | HTML/XML parser |
| python-docx | MIT | Word documents |
| openpyxl | MIT | Excel files |
| pandas / numpy | BSD-3-Clause | Data processing |
| reportlab | BSD-3-Clause | PDF generation |
| pydub | MIT | Audio editing (requires ffmpeg) |
| moviepy | MIT | Video editing (requires ffmpeg) |

## Windows / Hardware / IoT

| Project | License | Usage |
| --- | --- | --- |
| pyautogui | BSD-3-Clause | Keyboard/mouse automation |
| pyperclip | BSD-3-Clause | Clipboard |
| uiautomation | MIT | Windows UI Automation |
| pywin32 | PSF-2.0 | Windows COM/WMI |
| WMI | MIT | Windows management |
| pyserial | BSD-3-Clause | Serial ports |
| paho-mqtt | EPL-2.0 / EDL-1.0 | MQTT |
| APScheduler | MIT | Scheduled tasks |
| watchdog | Apache-2.0 | File watching |
| psutil | BSD-3-Clause | Process/system info |
| GitPython | BSD-3-Clause | Git operations |
| qrcode / pyqrcode / segno | BSD / BSD / BSD | QR codes |
| tqdm | MPL-2.0 / MIT | Progress bars |
| onnxruntime | MIT | Local image model inference (optional) |
| chromadb / sentence-transformers | Apache-2.0 | Optional vector memory |
| PyTorch | BSD-3-Clause | Optional local models |

## External Programs (not bundled)

- **FFmpeg** — LGPL/GPL depending on build; required by audio/video tools.
- **Mosquitto** — EPL-2.0 / EDL-1.0; Windows installer stored under `TG HELPER/mosquitto/`.

If you redistribute TG HELPER, keep the upstream license texts for the packages
you ship and comply with their attribution requirements.
