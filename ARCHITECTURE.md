# ScreenReplay — Архитектура

Версия 0.2.1. Ядро записи не зависит от интерфейса: `AppCore` собирает движки и предоставляет потокобезопасный фасад, UI (Win32 + Direct2D) и CLI (`sr_cli`) используют один и тот же `ScreenReplayCore`.

## 1. Общая схема

```
                      ┌───────────────────────────── UI thread (Win32 + Direct2D) ─────────────────────────────┐
                      │ App (окно, страницы, ввод)  TrayManager (трей/меню/уведомления)  HotkeyManager (RegisterHotKey) │
                      └───────────────▲───────────────────────────────┬──────────────────────────────────────────────┘
                            PostMessage│WM_APP_*                      │ действия (Start/Stop, ApplySettings, SaveReplay…)
                      ┌───────────────┴───────────────────────────────▼──────────────────────────────────────────────┐
                      │ AppCore: настройки (SettingsManager, JSON), триггеры, горячие клавиши, перф-монитор, галерея     │
                      └───────────────┬───────────────────────────────┬──────────────────────────────────────────────┘
                                      │                               │
                  ┌───────────────────▼─────────────────┐   ┌─────────▼───────────────────────────────────────┐
                  │ VideoPipeline (1 поток)             │   │ AudioEngine (1 поток)                          │
                  │ CaptureEngine → RenderWithCursor    │   │ WASAPI loopback / mic / process loopback       │
                  │ → GpuConverter → NvEncoder → Packet │   │ → swresample (48k stereo float) → AacEncoder   │
                  └───────────────────┬─────────────────┘   └─────────┬───────────────────────────────────────┘
                                      │ Packet(track=0, video)        │ Packet(track=1..3, audio)
                                      └───────────────┬───────────────┘
                                                      ▼  RecordingManager::OnPipelinePacket
                                        ┌─────────────────────────────┐
                                        │ sinksMu                     │
                                        ├──────────────┬──────────────┤
                                        ▼              ▼              │
                              ReplayBuffer (RAM ring /   RecordingSession (writer thread,
                              SSD segment ring)           bounded queue, muxer, finalize/split)
                                        │                     │
                                        ▼                     ▼
                              save worker thread → MediaMuxer (final MP4/MKV)   live .srpart → MediaRemuxer → final file
```

## 2. Модули

| Модуль | Файлы | Ответственность |
|---|---|---|
| common | `src/common/*` | время (QPC), строки UTF‑8/UTF‑16, пути, JSON, асинхронный логгер, `Settings`/`SettingsManager` (JSON, валидация, атомарная запись, профили) |
| HardwareDetector | `src/hardware/*` | перечисление мониторов/адаптеров DXGI, CPU/RAM, кэшированная проверка NVENC (кодеки, версия API) |
| CaptureEngine | `src/capture/*` | Режим монитора: D3D11-устройство на адаптере монитора, `IDXGIOutputDuplication`, захват кадра в GPU-текстуру, состояние курсора, GPU-отрисовка курсора (HLSL VS/PS 5.0, blend state). Режим окна: Windows Graphics Capture (C++/WinRT, `IGraphicsCaptureItemInterop::CreateForWindow`, `Direct3D11CaptureFramePool::CreateFreeThreaded`, событие `FrameArrived` → последний `Direct3D11CaptureFrame` под мьютексом, копирование в `cleanTex` на потоке захвата; курсор/рамка — ОС). Восстановление: ACCESS_LOST / DEVICE_REMOVED / смена режима / закрытие или пересоздание окна |
| GpuConverter | `src/encoder/GpuConverter.*` | `ID3D11VideoProcessor`: BGRA (или 10‑бит RGB) → NV12 (BT.709 limited) + масштабирование, пул из 4 NV12-текстур, кэш input view |
| NvEncoder | `src/encoder/NvEncoder.*` | динамическая загрузка `nvEncodeAPI64.dll` (API 12.0), выбор кодека по фактическим GUID, пресет через `nvEncGetEncodePresetConfigEx`, RC (CBR/VBR/CQP), GOP, повтор SPS/PPS, регистрация D3D11-текстур (`nvEncRegisterResource`) один раз, кодирование без ожидания (`nvEncLockBitstream` блокирует поток) |
| VideoPipeline | `src/recording/VideoPipeline.*` | один поток: инициализация цепочки, ожидание первого кадра, CFR-пейсинг (дедлайн-цикл, `AcquireNextFrame` с таймаутом до дедлайна), дубликаты кадров, пропуск при отставании, восстановление цепочки, статистика (FPS, битрейт, пропуски), извлечение extradata из ключевых кадров |
| AudioEngine | `src/audio/AudioEngine.*` | один аудио-поток: WASAPI shared mode + event callbacks, loopback/mic/process-loopback, `swr` → 48 кГц стерео float, громкость, PTT/мьют, AAC-энкодер на источник, IMMNotificationClient → перезапуск источников, уровни dBFS |
| PacketPool | `src/media/PacketPool.*` | пул переиспользуемых `Packet` (shared_ptr с кастомным deleter): объект и ёмкость `data` возвращаются в пул при освобождении последней ссылки; лимиты по умолчанию 64 объекта / 64 МБ; статистика (acquire/reused/released/dropped). Видео‑пакет создаётся из пула в `VideoPipeline` до `NvEncoder::Encode`, аудио‑пакет заворачивается в пул в колбэке `AudioEngine`. `ReplayBuffer::Push(shared_ptr<const Packet>)` и `RecordingSession::Enqueue(shared_ptr<const Packet>)` делят один пакет без копирования; writer читает его как read-only и передаёт ребейзнутые PTS/DTS в `MediaMuxer::Write(pkt, err, pts, dts)`. |
| AacEncoder | `src/media/AacEncoder.*` | AAC-LC (FFmpeg), выравнивание в кадры 1024 сэмпла, обработка разрывов (паддинг хвоста), удаление отрицательного priming-пакета, PTS в микросекундах |
| MediaMuxer | `src/media/MediaMuxer.*` | FFmpeg libavformat: MP4 (fragmented для live / faststart для финальных) и MKV; видеопоток + до 3 аудио-AAC; Annex‑B H.264/HEVC и OBU AV1; `AVFMT_FLAG_FLUSH_PACKETS` |
| MediaRemuxer | `src/media/MediaRemuxer.*` | remux без перекодирования (финализация/восстановление), обрезка по ключевым кадрам, probe, миниатюры (libswscale → BMP) |
| ReplayBuffer | `src/buffer/*` | кольцевой буфер `StoredPacket` (общие `shared_ptr` на пакеты или сегменты), вытеснение по PTS с запасом 3 с, сегменты SSD по 8 МБ (мягкий) / 48 МБ (жёсткий), выбор ключевого кадра ≤ целевого времени, удержание сегментов снимками |
| RecordingSession | `src/recording/RecordingSession.*` | writer-поток, ограниченная очередь (drop до следующего keyframe), ленивое открытие муксера на первом keyframe, ребейз PTS, сплит по keyframe, финализация (MP4: fragmented→faststart remux; MKV: rename), восстановление `.srpart.*` |
| RecordingManager | `src/recording/RecordingManager.*` | состояние (запись/повторы), жизненный цикл pipeline, конфигурация ReplayBuffer (auto RAM/SSD), фан-аут пакетов, очередь save-заданий с отложенным пост-окном, синхронное сохранение, применение настроек (немедленно/отложенно во время записи) |
| ProcessWatcher | `src/triggers/ProcessWatcher.*` | правила автозапуска (`AppAutoRule`): снимки процессов Toolhelp32 по waitable timer (2 с) только при наличии включённых правил; события `started`/`ended` для процесса правила; нормализация имён (`game` → `game.exe`, нижний регистр); без внедрения в процессы |
| EventTriggerEngine | `src/triggers/*` | интервальный waitable timer, громкость (гистерезис/пауза), внешнее событие `Local\ScreenReplay.Trigger.<name>`, наблюдатель журнала (`ReadDirectoryChangesW` + `FILE_NOTIFY_INFORMATION` + чтение хвоста), пользовательские горячие клавиши |
| HotkeyManager | `src/hotkeys/*` | парсинг/канонизация комбинаций, `RegisterHotKey` на скрытом окне, проверка конфликтов (внутренние + пробная регистрация), PTT через `WH_KEYBOARD_LL` только для чтения назначенной клавиши |
| PerformanceMonitor | `src/perf/*` | `GetSystemTimes`, `GetProcessTimes`, `GetProcessMemoryInfo`, `GlobalMemoryStatusEx`, `GetDiskFreeSpaceEx`, PDH `\GPU Engine(*)\Utilization Percentage` для процесса (engtype VideoEncode / все движки); pull-модель |
| StorageManager | `src/storage/StorageManager.*` | папки сохранения (игры), имена, список видео, лимит диска и удаление старых, санитизация имён, определение активного процесса |
| Screenshot | `src/storage/Screenshot.*` | BitBlt основного монитора → PNG через WIC |
| GalleryManager | `src/gallery/*` | список записей с JSON-кэшем метаданных, сортировки, миниатюры по запросу, обрезка, переименование, удаление, открытие в проводнике/плеере |
| AppCore | `src/app/AppCore.*` | инициализация (лог, настройки, железо, восстановление), регистрация/валидация хоткеев с откатом, действия, нотификации, связь триггеров с сохранением повторов, автомат автозапуска по правилам процессов (owned/suppressed) |
| UI | `src/ui/*` | окно, Direct2D-рендер, immediate-mode виджеты (`Ui`), 12 страниц (включая «Автозапуск приложений» и режим захвата окна на странице «Запись экрана»), трей, автозапуск, единый экземпляр, DPI-awareness, скрытие окна в трей с остановкой таймера |
| CLI | `src/tools/SrCli.cpp` | `info`, `record`, `replay`, `probe`, `screenshot`, `recover`, `idle` для тестов и диагностики |

## 3. Потоки и синхронизация

| Поток | Кто создаёт | Работа | Ожидание |
|---|---|---|---|
| UI / главный | процесс | окно, D2D, хоткеи (`RegisterHotKey`→WM_HOTKEY), таймер 1 Гц, трей | `GetMessage` |
| VideoPipeline | `VideoPipeline::Start` | захват/конвертация/NVENC/пейсинг | `AcquireNextFrame(timeout≤20 мс)` — ядро блокирует до нового кадра или таймаута; при простое таймаут = остаток до дедлайна. Нет busy-loop |
| AudioEngine | `AudioEngine::Start` | WASAPI + AAC | `WaitForMultipleObjects` на stop/wake/события источников |
| RecordingSession writer | `RecordingSession::Start` | очередь → муксер → финализация | condition_variable |
| Save worker | `RecordingManager::Initialize` | отложенные и мгновенные сохранения повторов | condition_variable (wait_until due) |
| Logger worker | `Logger::Init` | запись строк в файл | condition_variable |

Блокировки: `sinksMu` (фан-аут пакетов ↔ создание/останов сессии), `pipeMu` (сериализация start/stop/apply), `ReplayBuffer::mu_` (короткие критические секции; копирование данных на диск читается вне блокировки через `OVERLAPPED`-хэндл сегмента), `RecordingSession` очередь, `saveMu`. Колбэки из рабочих потоков в UI передаются только через `PostMessage` (никаких блокирующих `SendMessage`).

## 4. Путь видео без копирования в RAM

1. `AcquireNextFrame` → `CopyResource` в `cleanTex` (GPU→GPU), `ReleaseFrame` сразу.
2. На тике кодирования `RenderWithCursor`: `CopyResource(cleanTex → workTex)` + отрисовка квада курсора (шейдер) в `workTex` (RT).
3. `GpuConverter::Convert(workTex)` → `VideoProcessorBlt` в одну из 4 NV12-текстур (пул, RR/RT).
4. `NvEncoder::Encode(poolIdx)`: `ID3D11DeviceContext::Flush()` → `nvEncMapInputResource` (зарегистрированный ресурс) → `nvEncEncodePicture` → `nvEncLockBitstream` (ожидание завершения без опроса) → копирование только сжатого битстрима в `Packet` → unlock/unmap.

Память: 4 NV12 текстуры 1080p (≈12 МБ VRAM) + workTex/cleanTex 2560×1440 BGRA (≈28 МБ VRAM), отсутствие staging-копий. `Packet` для видео — единственная аллокация на кадр (вектор с битстримом), для аудио — буферы переиспользуются (`pendingL/R`, `gained`).

## 5. Шкала времени и A/V синхронизация

- `originUs = NowUs()` (QPC) в момент первого кадра; все PTS в микросекундах относительно origin. Видео: `pts = frameIndex * 1e6 / fps`, `dts = pts` (B‑кадры отключены: `frameIntervalP=1`). Аудио: `endUs = NowUs() − origin` в момент чтения буфера, `startUs = endUs − frames*1e6/48000`.
- Разрывы (тишина loopback, мьют, смена устройства) допустимы: `AacEncoder` при скачке PTS > 4 мс дополняет хвост тишиной до полного кадра и начинает новый «run» с нового PTS, поэтому дрейф не накапливается.
- При ребейзе для файла/клипа из PTS вычитается начало (0 для live-записи; PTS ключевого кадра для клипа повтора).

## 6. Мгновенный повтор: алгоритм

- `Push(Packet&&)` (под `mu_`): RAM — `shared_ptr<Packet>` в `deque`; SSD — заголовок 48 байт + данные в сегмент (roll на keyframe при >8 МБ, жёсткий предел 48 МБ), `fflush` на keyframe и перед снимком; `EvictLocked`: удаление записей с `pts < newest − duration − 3 c`; для RAM дополнительно лимит байт. Сегменты SSD удаляются деструктором `DiskSegment`, когда исчезают все ссылки (включая снимки), поэтому активные сохранения не ломаются вытеснением.
- `TakeSnapshot(windowUs, endPtsUs)`: `end` = newest video PTS ≤ `endPtsUs` (или newest); `target = end − window`; выбирается самый свежий keyframe ≤ `target` (если его уже нет — самый ранний доступный); пакеты с `pts ≥ keyPts` и `pts ≤ end` копируются в снимок метаданных (данные не копируются; для SSD снимок удерживает `shared_ptr<DiskSegment>`).
- Сохранение (save worker): снимок → `MediaMuxer` (MP4 faststart / MKV), extradata = SPS/PPS(/VPS/AV1 seq) из первого keyframe снимка, аудио-дорожки — только реально присутствующие в снимке, PTS ребейзятся на `keyPts`. Файл: `Видео\ScreenReplay\[<Игра>\]ScreenReplay_<Тег>_<дата>.mp4`.
- Триггеры с пост-окном: в момент события `endPtsUs = newestPts + post`, задача ставится с `dueWallUs = now + post`; воркер ждёт `dueWallUs` и делает снимок с `window = pre + post` и `endPtsUs`.

## 7. Надёжность и восстановление

- **ACCESS_LOST** (смена разрешения, блокировка, переключение мониторов): `CaptureEngine::Recover` пересоздаёт `IDXGIOutputDuplication` (до 8 попыток с backoff), затем цепочка конвертер/энкодер пересобирается; ключевой кадр нового энкодера повторяет SPS/PPS, live-муксер продолжает работу; аудио не прерывается.
- **DEVICE_REMOVED/RESET**: полное пересоздание D3D11-устройства и цепочки (до 5 попыток).
- **Ошибка открытия NVENC/неподдерживаемое разрешение**: pipeline останавливается, `StartRecording` возвращает ошибку с текстом NVENC.
- **Аварийное завершение**: live-файл `.srpart.mp4` фрагментирован и содержит `ftyp+moov` в начале; `RecordingSession::RecoverIncompleteFiles` (при старте AppCore и `sr_cli recover`) перемуксирует его в обычный faststart MP4; MKV переименовывается.
- **Диск/очередь**: при переполнении очереди видео-пакеты пропускаются до следующего keyframe (`dropUntilKey`), аудио и ReplayBuffer не затрагиваются; при ошибке записи муксера она логируется и не роняет поток; при ошибке финализации `.srpart` остаётся для ручного/автоматического восстановления.
- **Аудио**: ошибка чтения/инициализации → перезапуск источников по уведомлению; при смене устройства по умолчанию `IMMNotificationClient::OnDefaultDeviceChanged` будит аудио-поток.

## 8. Настройки и конфигурация

`Settings` (JSON в `%LOCALAPPDATA%\ScreenReplay\settings.json`, в портативном режиме — `<exe>\data\settings.json`): general, video, audio, replay, recording, triggers, hotkeys, performance. При загрузке значения clamp’ятся; неизвестные кодеки/контейнеры/режимы заменяются безопасными значениями. Сохранение атомарное (`.tmp` + `MoveFileEx(REPLACE_EXISTING|WRITE_THROUGH)`). `AppCore::ApplySettings` сначала валидирует/регистрирует хоткеи (при ошибке — откат), затем сохраняет настройки и применяет их к `RecordingManager`/`EventTriggerEngine`/`GalleryManager`/`PerformanceMonitor`. Во время активной записи несовместимые с текущим потоком изменения откладываются до её остановки (`pipelineNeedsRestart`), несовместимые с записью переключатели (mute, PTT, длительность буфера при том же режиме) применяются сразу.

### Автозапуск приложений (правила процессов)

`AppAutoRule{process, enableReplay, startRecording, enabled}` хранятся в `settings.autoRules`. `ProcessWatcher` нормализует имя процесса (`game` → `game.exe`, нижний регистр, без пути), оставляет первое включённое правило на процесс и держит waitable timer с периодом 2 с только пока набор правил не пуст (без правил поток ждёт события и не потребляет CPU). На каждом тике снимается список процессов (Toolhelp32) и вычисляется разница с предыдущим активным набором: `started`/`ended` для процесса правила. При `ApplyRules` процессы, выпавшие из правил, сразу получают `ended`.

`AppCore` ведёт автомат владения: `autoReplayRules` (активные процессы), `autoReplayOwned` (буфер включён автоматикой и пользователь его не трогал), `autoReplaySuppressed` (пользователь выключил буфер вручную во время игры). Старт процесса: при `!suppressed && !owned && !IsReplayEnabled()` → `ApplyReplayEnabled(true, process)` и `owned = true`. Выход: когда набор активных процессов пуст — `ApplyReplayEnabled(false, process)`, только если `owned`; флаги сбрасываются. Публичный `SetReplayEnabled` (UI/хоткей/трей) выставляет приоритет пользователя: включение → `owned = false, suppressed = false`; выключение при активных правилах → `suppressed = true, owned = false`. Аналогично для записи (`autoRecordRules`, `autoRecordOwned`; ручные `StartRecording`/`StopRecording` снимают владение). Уведомления с префиксом «Автозапуск», событие состояния для UI. `ProcessWatcher::ActiveProcesses()` питает строку статуса на странице «Автозапуск приложений».

### Захват окна (Windows Graphics Capture)

`CaptureEngine::OpenWindow(hwnd, captureCursor)` устанавливает `windowMode=true`, создаёт D3D11-устройство на адаптере монитора, содержащего окно (`MonitorFromWindow` → `EnumerateDisplays`), и запускает WGC: элемент окна, `IDirect3DDevice` через `CreateDirect3D11DeviceFromDXGIDevice`, пул кадров `CreateFreeThreaded` (3 буфера, BGRA8), подписки `FrameArrived`/`Closed`, сессия с `IsCursorCaptureEnabled` и (при поддержке) `IsBorderRequired(false)`, `StartCapture()`. Обработчик `FrameArrived` не трогает D3D11-контекст: он лишь сохраняет последний кадр в `WgcState::pending` (заменяя предыдущий) и сигналит `event`. Поток пайплайна в `AcquireFrame` ждёт событие, забирает кадр, получает `ID3D11Texture2D` через `IDirect3DDxgiInterfaceAccess`, копирует в `cleanTex` и при изменении размера/формата выставляет `sizeChanged`; `VideoPipeline` в этом случае пересобирает `GpuConverter`+`NvEncoder`. Ручной курсорный оверлей в режиме окна не рисуется (курсор уже в кадре WGC). `RecoverWindow` при потере устройства пересоздаёт устройство, иначе пересоздаёт элемент/пул/сессию (до 8 попыток с backoff). Сборка без C++/WinRT/SDK не содержит WGC-код (`#ifdef SR_HAVE_WGC`), `OpenWindow` возвращает понятную ошибку. CMake подключает `cppwinrt`-заголовки Windows SDK и `windowsapp.lib`.

## 9. Расширяемость

- **Кодеки**: `VideoEncoder` сейчас единственная реализация `NvEncoder`; для AMF/QSV достаточно добавить бэкенд с тем же контрактом (Open/RegisterInputTexture/Encode) и подключить его в `VideoPipeline::buildChain` по результату `HardwareDetector` (`amfRuntimePresent`, `qsvRuntimePresent`).
- **Захват окна**: `CaptureEngine` инкапсулирует источник кадров; WGC-источник должен отдавать D3D11-текстуру того же устройства/формата в `FrameTexture()`.
- **Игровые события**: `EventTriggerEngine` — независимые источники; плагин игры реализует наблюдение за своим API/логом и вызывает `TriggerEvent{source, name, pre, post}`; внешний интерфейс уже доступен через именованное событие Win32.
- **UI**: `Ui` — небольшой immediate-mode слой (кнопки, тумблеры, слайдеры, комбо, поля ввода, сегменты, всплывающие списки); новая страница добавляется методом `DrawXxxPage` и пунктом в `Page`/`kPageNames`.

## 10. Тестируемость

- Ядро не зависит от Win32-окна (кроме `HotkeyManager`/`AppCore`, которые тестируются на скрытом message-only окне).
- Юнит-тесты (`tests/test_*.cpp`, 50 тестов) покрывают JSON/настройки, ReplayBuffer (RAM, SSD, выравнивание по keyframe, вытеснение, снимки при вытеснении/очистке, сегменты), хоткеи, AAC/муксер/ремюксер/обрезку/миниатюры (включая реальные H.264/AAC клипы, сгенерированные ffmpeg CLI), триггеры (внешнее событие, громкость с гистерезисом, горячие клавиши, журнал), галерею, квоты, восстановление, AppCore (валидация хоткеев и откат, персистентность, mute-хоткей).
- Интеграционные сценарии (`scripts/integration-test.ps1`) работают через `sr_cli` на реальном NVENC.
- Производительный сценарий (`scripts/perf-bench.ps1`) воспроизводит замеры из docs/PERFORMANCE.md.
