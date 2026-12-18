# ScreenReplay 0.1.0 MVP — Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.
> Статус: план составлен ретроспективно по фактически выполненной и проверенной работе (все пункты отмечены `[x]`); используется как карта кодовой базы для дальнейших изменений.

**Goal:** Рабочий MVP ScreenReplay 0.1.0: запись экрана (DXGI + NVENC zero-copy), звук (WASAPI + AAC), мгновенные и автоматические повторы из закодированных пакетов, горячие клавиши, трей, UI, галерея, установщик/portable, тесты и документация.

**Architecture:** независимое ядро `ScreenReplayCore` (статическая библиотека) + тонкие клиенты `ScreenReplay.exe` (Win32/Direct2D UI) и `sr_cli.exe`. Потокобезопасный `AppCore` связывает движки; пакеты от `VideoPipeline` и `AudioEngine` Fan‑out в `ReplayBuffer` и `RecordingSession`; FFmpeg используется только для муксинга/AAC/ремюкса/миниатюр.

**Tech Stack:** C++20, MSVC 14.44, CMake + Ninja, Win32, Direct3D 11 (VideoProcessor, shaders), DXGI Desktop Duplication, NVENC SDK 12.0 (dynamic `nvEncodeAPI64.dll`), WASAPI, libswresample, FFmpeg shared (libavformat/libavcodec/libavutil/libswscale/libswresample), Direct2D/DirectWrite, WIC, PDH, NSIS 3.

**Spec:** `docs/superpowers/specs/2026-12-18-screenreplay-design.md` · Требования: `PRD.md` · Архитектура: `ARCHITECTURE.md`

## Global Constraints

- C++20; только Win32/DirectX/FFmpeg/NVENC; без Electron/Chromium/Python/Java в рантайме; без сети, телеметрии, рекламы.
- Никаких инъекций DLL, чтения памяти игр, обхода античитов.
- Аппаратное кодирование NVENC; программный фолбэк не используется; недоступные кодеки не предлагаются.
- Zero-copy путь кадра GPU→NVENC; отсутствие активных циклов ожидания/опроса; ограниченные очереди и кэши; минимальное число потоков.
- Единая шкала времени (QPC, мкс), ключевые кадры с повторяемыми SPS/PPS, сохранение повторов без перекодирования и без остановки записи.
- Целевые показатели: простой <0,5 % CPU / ≤50 МБ; запись ≤2 % CPU (желательно), ≤100 МБ без буфера; снижение FPS в играх ≤1–3 % (проверяется на целевом ПК).
- Версия 0.1.0; документация на русском; FFmpeg GPL — только динамические библиотеки с лицензией.

## Review Focus

1. Гонки при остановке записи/повторов во время активного сохранения (снимок удерживает сегменты; `sinksMu`, `pipeMu`).
2. Переполнение очереди записи / медленный диск: пропуск видео до keyframe без роста памяти и без порчи аудио/повторов.
3. Конфликты/откат горячих клавиш при применении настроек (включая обмен комбинациями и пользовательские триггеры).
4. Разрывы и смена аудиоустройства: PTS не назад, нет накопления дрейфа, перезапуск источников.
5. Аварийное завершение и восстановление: `.srpart.*` не должен теряться/попадать в галерею; финализация MP4/MKV.

---

### Task 1: Каркас проекта, сборка, общие утилиты — [x]
Files: `CMakeLists.txt`, `CMakePresets.json`, `scripts/build.ps1`, `src/common/{Common,Json,Logger,Settings}.*`, `tests/test_framework.h`, `tests/test_main.cpp`.
Tests: `json_roundtrip`, `json_invalid`, `settings_defaults_balanced`, `settings_save_load_roundtrip`, `settings_clamping_and_profiles`, `settings_corrupt_file`, `hotkey_bindings_list`.

### Task 2: Горячие клавиши — [x]
Files: `src/hotkeys/HotkeyManager.*`, `tests/test_hotkeys.cpp`.
Tests: парсинг/канонизация/ошибки, регистрация/конфликты/освобождение, глобальная занятость (F19), PTT hook API.
Verify: `sr_tests.exe` — все тесты зелёные.

### Task 3: Циклический буфер повторов — [x]
Files: `src/media/Packet.h`, `src/buffer/ReplayBuffer.*`, `tests/test_replay_buffer.cpp`.
Tests: 15 тестов (RAM/SSD, выравнивание по keyframe, endPts, лимиты, вытеснение, сегменты, payload integrity, переключение режимов, out-of-order PTS, audio-only).
Verify: `sr_tests.exe`.

### Task 4: Медиа-слой FFmpeg (AAC, муксер, ремюксер, обрезка, миниатюры) — [x]
Files: `src/media/{MediaTypes,AacEncoder,MediaMuxer,MediaRemuxer}.*`, `tests/test_media.cpp`.
Tests: ASC, Annex‑B/HEVC/AV1 извлечение, RMS, AAC (PTS/priming/разрывы), аудио‑only мукс/remux, реальные H.264/AAC клипы (probe, remux, trim, miniatura, ошибки), crash‑восстановление усечённого fragmented MP4.
Verify: `sr_tests.exe`.

### Task 5: Аппаратное определение и NVENC — [x]
Files: `src/encoder/{NvEncoder,GpuConverter}.*`, `src/hardware/HardwareDetector.*`.
Verify: `sr_cli info` → `NVENC_AVAILABLE=1`, H264/HEVC=1, AV1=0 (RTX 3060 Ti), 2 дисплея.

### Task 6: Захват экрана DXGI + GPU‑курсор — [x]
Files: `src/capture/CaptureEngine.*`.
Verify: входит в интеграционные прогоны записи; восстановление при ACCESS_LOST реализовано.

### Task 7: Видео‑пайплайн — [x]
Files: `src/recording/VideoPipeline.*`.
Verify: `sr_cli record` 720p/1080p/1440p/исходное, H.264/HEVC, CFR 30/60, пропуски 0–0,7 %.

### Task 8: Аудио‑движок — [x]
Files: `src/audio/AudioEngine.*`.
Verify: запись с системным звуком (тон 440 Гц) → AAC‑дорожка 48k stereo, mean −24,1 дБ; юнит‑тесты AAC.

### Task 9: Запись и финализация — [x]
Files: `src/recording/{RecordingSession,RecordingManager}.*`, `src/storage/StorageManager.*`.
Verify: интеграционные тесты записи MP4/MKV, автосплит (60 с + 10 с), восстановление после `Stop-Process -Force` (4,0 с валидный MP4), квоты (юнит‑тест).

### Task 10: Автоматические повторы — [x]
Files: `src/triggers/EventTriggerEngine.*`, `tests/test_app.cpp (triggers_*)`.
Tests: внешнее событие, громкость/гистерезис/cooldown/реарм, пользовательские хоткеи, журнал.

### Task 11: Мониторинг производительности, скриншоты, галерея — [x]
Files: `src/perf/PerformanceMonitor.*`, `src/storage/Screenshot.*`, `src/gallery/GalleryManager.*`, `src/storage/StorageManager.*`.
Tests: `performance_monitor_sampling`, `gallery_list_rename_delete_and_trim`, `storage_quota_deletes_oldest`; CLI `screenshot` → PNG 2560×1440.

### Task 12: Фасад приложения (AppCore) — [x]
Files: `src/app/AppCore.*`, `tests/test_app.cpp (appcore_settings_validation_and_actions)`.
Tests: валидация/откат хоткеев, персистентность, mute‑хоткей, безопасные вызовы.

### Task 13: CLI и smoke‑проверки — [x]
Files: `src/tools/SrCli.cpp`.
Verify: `info`, `record`, `replay`, `probe`, `screenshot`, `recover`, `idle`; `scripts/integration-test.ps1` — 14/14.

### Task 14: UI (Win32 + Direct2D), трей, автозапуск — [x]
Files: `src/ui/{App.h,App.cpp,Pages.cpp,Pages2.cpp,Ui.h,Ui.cpp,TrayManager.*,Theme.h}`, `res/ScreenReplay.rc`, `scripts/gen_icon.py`.
Verify: запуск GUI, навигация по страницам, включение повторов и сохранение из UI, старт/стоп записи из UI, скриншоты страниц; исправлен баг `Ui::Toggle`.

### Task 15: Упаковка, CI, документация, производительность — [x]
Files: `installer/ScreenReplay.nsi`, `scripts/{fetch-deps,package,integration-test,perf-bench}.ps1`, `.github/workflows/build.yml`, `.gitignore`, `README.md`, `PRD.md`, `ARCHITECTURE.md`, `ROADMAP.md`, `CHANGELOG.md`, `docs/{USER_GUIDE,PERFORMANCE,TESTING}.md`, `docs/superpowers/*`.
Verify: `scripts/package.ps1` → zip + setup EXE; тихая установка/запуск/удаление; `scripts/perf-bench.ps1` → отчёт в PERFORMANCE.md.
