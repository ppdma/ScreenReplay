# ScreenReplay — инструкции для агента

## О проекте

**ScreenReplay** — лёгкая нативная программа для Windows 10/11 x64: запись экрана/окна и мгновенные повторы (аналог NVIDIA ShadowPlay Instant Replay). C++20, Win32 + Direct2D, DirectX 11, DXGI Desktop Duplication, Windows Graphics Capture, NVIDIA NVENC, WASAPI, FFmpeg (libavformat/libavcodec/libavfilter, динамические DLL). Без Electron/Python/Java, без телеметрии и облака, без DLL-инъекций и обхода античитов.

- Репозиторий: `C:\OpenCode\ScreenReplay` (remote: `https://github.com/ppdma/ScreenReplay.git`).
- Текущая выпущенная версия: **0.10.0** (тег `v0.10.0`, коммит `8a76590`).
- Язык общения с пользователем — русский. Языки интерфейса — **только русский и английский**.

## Что прочитать в начале нового чата

1. `AGENTS.md` (этот файл).
2. `docs/HANDOFF.md` — актуальное состояние, что проверено, что осталось, особенности среды.
3. `.opencode/skills/screenreplay-dev/SKILL.md` — подробные инварианты кода, архитектура, типичные ошибки (загружается также через навык `screenreplay-dev`).
4. `CHANGELOG.md`, `ROADMAP.md`, `docs/TESTING.md` — история, планы, честный статус проверок.

## Приоритеты и жёсткие ограничения

1. **Производительность → стабильность → минимальные ресурсы → качество → функциональность → UI.** Не ухудшать горячий путь захвата/кодирования и потребление ресурсов.
2. **Только NVIDIA NVENC.** AMD AMF / Intel Quick Sync отложены: нет тестового оборудования (Radeon/Arc). Не добавлять их без явного запроса и реальной проверки на железе.
3. **Отклонено пользователем:** запись 10-бит HEVC, профили под конкретные игры. Не предлагать повторно.
4. **Локализация только RU + EN.** Новые строки интерфейса переводимы (см. навык). Никаких других языков.
5. Никаких инъекций в процессы, чтения памяти игр, обхода античитов. Единственный сетевой компонент — отключаемая проверка обновлений GitHub Releases.
6. Не добавлять тяжёлых runtime-зависимостей; JSON/логгер/тесты — собственные. FFmpeg — только динамические библиотеки.
7. Подпись бинарников (Authenticode) пока только обсуждена, не внедрена: нет сертификата.

## Сборка, тесты, упаковка

```powershell
powershell -ExecutionPolicy Bypass -File scripts\build.ps1 -Config debug      # или release
.\build\debug\sr_tests.exe                 # 62 юнит-теста; закрыть работающий ScreenReplay.exe (глобальные хоткеи!)
.\build\release\sr_tests.exe
powershell -ExecutionPolicy Bypass -File scripts\integration-test.ps1 -Exe .\build\release\sr_cli.exe
powershell -ExecutionPolicy Bypass -File scripts\perf-bench.ps1 -Dir .\build\release -WithGuiIdle
powershell -ExecutionPolicy Bypass -File scripts\package.ps1 -Config release -Version 0.10.0 -NsisDir <nsis-3.11>
```

- `build.ps1` сам подтягивает `vcvars64.bat` из VS Build Tools 2022; `cmake.exe`/`ninja.exe` — из `Common7\IDE\CommonExtensions\Microsoft\CMake`.
- При `LNK1168` закрыть запущенный `ScreenReplay.exe`.
- NSIS 3.11: `C:\Users\Drozd\AppData\Local\Temp\opencode\deps\nsis-3.11\makensis.exe` (если каталога нет — скачать zip с SourceForge, см. навык).
- FFmpeg/nv-codec-headers восстанавливаются `scripts/fetch-deps.ps1`.
- В среде пользователя `git` может отсутствовать в `PATH`; MinGit лежит в `C:\Users\Drozd\AppData\Local\Temp\opencode\deps\tools\mingit\cmd\git.exe` (если каталог очищен — скачать MinGit с GitHub, см. `docs/HANDOFF.md`).

### Ограничения среды (важно для тестов)

- Среда — Windows 10 VM (RTX 3060 Ti, драйвер 528.02, SDR-стол, без игр и микрофона).
- **Если рабочий стол заблокирован** (`LogonUI` в процессах), DXGI `DuplicateOutput` возвращает `0x80070005`, а `CopyFromScreen` — ошибку 5. Это ограничение блокировки сеанса, а не баг: запись монитора, скриншоты и большая часть интеграционного набора в это время падают. WGC-захват окна, экспорт файлов и NVENC при этом работают. Не «исправлять» код под эту ошибку; перезапустить тест на разблокированном столе.
- В CI (`windows-latest`, без NVIDIA GPU) интеграционные GPU-сценарии пропускаются (`-SkipOnNoGpu`), юнит-тесты обязательны.

## Архитектура кратко

- `src/common` — типы, JSON, логгер, локализация (`Localization.*`), утилиты.
- `src/hardware` — определение GPU/NVENC и дисплеев.
- `src/capture` — DXGI Desktop Duplication и WGC-захват окна, GPU-курсор, нормализация HDR/10-бит в BGRA8 (`CaptureEngine`).
- `src/encoder` — `NvEncoder` (NVENC API 12), адаптивный пресет.
- `src/audio` — WASAPI loopback/микрофон/process loopback, AAC-дорожки.
- `src/media` — FFmpeg-обёртки: муксер, ремуксер, декодер, аудио, probe.
- `src/buffer`, `src/recording` — `ReplayBuffer` (RAM/SSD), запись, восстановление `.srpart.*`.
- `src/triggers`, `src/hotkeys`, `src/perf`, `src/storage`, `src/gallery` — триггеры, хоткеи, метрики, файлы/квоты, галерея.
- `src/app` — `AppCore` (состояние, настройки, повторы, запись, обновления `UpdateChecker`).
- `src/editor` — `ClipEditor.*`: модель проекта `.sred.json` (JSON v3), `ClipTimeMap` (глобальная скорость + слоу-мо зона), экспорт через NVENC.
- `src/ui` — Win32 + Direct2D immediate-mode UI: главное окно и страницы (`Pages*.cpp`, `PagesEditor.cpp`), встроенный плеер `MediaPlayer.*` (MFPlay/EVR).
- `src/tools/SrCli.cpp` — `sr_cli.exe` для интеграционных/перф-тестов.
- Тесты: `tests/test_*.cpp` (62 шт., собственный мини-фреймворк).

## Ключевые инварианты (полный список — в навыке)

- Горячий путь: DXGI → GPU-курсор → `GpuConverter` (VideoProcessor) → зарегистрированная в NVENC текстура; без копирования кадров в RAM и блокирующих опросов. UI обновляется 1 Гц и только при видимом окне.
- NVENC: `pictureStruct = NV_ENC_PIC_STRUCT_FRAME`, `frameIntervalP = 1`, `repeatSPSPPS/repeatSeqHdr = 1`, `context->Flush()` перед кодированием; первый keyframe — через `pipeline.RequestKeyframe()` после подключения сессии.
- Запись: live MP4 фрагментированный `*.srpart.mp4`, после `Finish()` — `Remux(..., faststart=true)`; MKV — rename.
- Захват всегда отдаёт в пайплайн BGRA8; HDR10/10-бит/scRGB нормализуются шейдером в `CaptureEngine`, не заменять на прямой VideoProcessor-вход для 10-бит.
- Хоткеи: внешняя занятость (NVIDIA App) — предупреждение, не блокирует сохранение/переназначение; жёсткая ошибка только синтаксис и дубликаты среди своих.
- UI immediate-mode: `Ui::Toggle` возвращает `true` только при клике; комбо-попапы модальны; кнопки, читающие текстовое поле, берут `uiState_.editBuffer`, если поле активно.
- Редактор: координаты аннотаций нормализованы относительно выходного кадра; `startSec/endSec` — по выходной шкале; при слоу-мо зоне время считается через `ClipTimeMap`, а не формулой `trimStart + clipTime*speed`.
- Новые строки UI/уведомлений/трея — через `Tr()`/`TrUtf8()`/`Ui::Text()` и словарь в `Localization.cpp` (RU + EN); для `Ui::Text` перевод применяется автоматически по русскому исходнику.
- Встроенный плеер: MFPlay + EVR, окно `ScreenReplayPlayerWindow`, Space/клик — пауза, R/Home — заново, Esc — закрыть; при ошибке галерея откатывается на внешний плеер.
- `installer/ScreenReplay.nsi` и `scripts/package.ps1` — **UTF-8 с BOM** (кириллица; иначе NSIS/PowerShell 5.1 ломают кодировку), `makensis` вызывается с `/INPUTCHARSET UTF8`.
- Portable: `portable.flag` рядом с exe → данные в `<exe>\data`, видео в `<exe>\Videos`; установщик удаляет флаг.

## Релиз

Порядок: обновить `CHANGELOG.md`, `ROADMAP.md`, при необходимости `docs/*` и `README.md`; поднять версию в **пяти местах**: `CMakeLists.txt`, `res/ScreenReplay.rc`, `scripts/package.ps1`, `installer/ScreenReplay.nsi`, `.github/workflows/build.yml`; собрать Debug и Release, прогнать `sr_tests.exe` (Debug+Release) и интеграционный набор; собрать пакет `scripts/package.ps1`; закоммитить, поставить тег `vX.Y.Z`, запушить (`git push origin master --tags` или текущая ветка), дождаться CI, проверить ассеты GitHub Release (`ScreenReplay-X.Y.Z-setup.exe`, `ScreenReplay-X.Y.Z-portable-win64.zip`).

## Текущее состояние и дальнейшие шаги

Подробно — в `docs/HANDOFF.md`. Кратко: все запланированные функции до 0.10.0 включительно реализованы и выпущены. Остались: AMD AMF/Intel QSV (только при наличии железа для проверки), подпись бинарников (после получения сертификата), 8-часовой соак и игровые бенчмарки на целевом ПК, проверка HDR-тонмаппинга на реальном HDR-мониторе, полное покрытие редких строк локализации.

## Правила работы

- Не заявлять о готовности без реального прогона сборки/тестов; если проверка заблокирована средой — честно указать, что именно не проверено и почему.
- Не переписывать исторические записи `CHANGELOG.md`; исправления статуса тестирования — в `docs/TESTING.md`/`HANDOFF.md`.
- При изменении поведения обновлять `CHANGELOG.md`, `ROADMAP.md` и профильные docs (`docs/USER_GUIDE.md`, `docs/TESTING.md`, `docs/PERFORMANCE.md`).
- Перед коммитом проверять `git status`; не коммитить `build/`, `dist/`, `third_party/ffmpeg/` (они в `.gitignore`).
