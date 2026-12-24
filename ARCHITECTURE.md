# ScreenReplay — Архитектура

Версия 0.10.0. Ядро записи не зависит от интерфейса: `AppCore` собирает движки и предоставляет потокобезопасный фасад, UI (Win32 + Direct2D) и CLI (`sr_cli`) используют один и тот же `ScreenReplayCore`.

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
| CaptureEngine | `src/capture/*` | Режим монитора: D3D11-устройство на адаптере монитора, `IDXGIOutputDuplication`, захват кадра в GPU-текстуру, состояние курсора, GPU-отрисовка курсора (HLSL VS/PS 5.0, blend state). Режим окна: Windows Graphics Capture (C++/WinRT, `IGraphicsCaptureItemInterop::CreateForWindow`, `Direct3D11CaptureFramePool::CreateFreeThreaded`, событие `FrameArrived` → последний `Direct3D11CaptureFrame` под мьютексом, копирование в `cleanTex` на потоке захвата; курсор/рамка — ОС). Восстановление: ACCESS_LOST / DEVICE_REMOVED / смена режима / закрытие или пересоздание окна. Нормализация формата (0.3.1, тонмаппинг 0.6.0): `FrameFormat()` всегда BGRA8; кадры `R10G10B10A2_UNORM` (HDR10 PQ) и `R16G16B16A16_FLOAT` (scRGB) в `RenderWithCursor` конвертируются в BGRA8 полноэкранным шейдером (`PSUnorm`: PQ EOTF → BT.2020→BT.709 → Reinhard 203 нит → gamma 2.2; `PSLinear`: gamma 2.2) перед курсором и `GpuConverter`; для BGRA8 — прямой `CopyResource`. В журнал пишутся формат стола и режим конвертации |
| GpuConverter | `src/encoder/GpuConverter.*` | `ID3D11VideoProcessor`: BGRA (или 10‑бит RGB) → NV12 (BT.709 limited) + масштабирование, пул из 4 NV12-текстур, кэш input view |
| NvEncoder | `src/encoder/NvEncoder.*` | динамическая загрузка `nvEncodeAPI64.dll` (API 12.0), выбор кодека по фактическим GUID, пресет через `nvEncGetEncodePresetConfigEx`, RC (CBR/VBR/CQP), GOP, повтор SPS/PPS, регистрация D3D11-текстур (`nvEncRegisterResource`) один раз, кодирование без ожидания (`nvEncLockBitstream` блокирует поток) |
| VideoPipeline | `src/recording/VideoPipeline.*` | один поток: инициализация цепочки, ожидание первого кадра, CFR-пейсинг (дедлайн-цикл, `AcquireNextFrame` с таймаутом до дедлайна), дубликаты кадров, пропуск при отставании, восстановление цепочки, статистика (FPS, битрейт, пропуски, средний QP, активный пресет), извлечение extradata из ключевых кадров; адаптивный режим: окно 5 с, при ≥ 3 % пропусков (≥ 3 кадров) — `AdaptivePresetName(base, +1)` и пересборка цепочки, после 30 с без пропусков — шаг назад (не более 3 шагов) |
| AudioEngine | `src/audio/AudioEngine.*` | один аудио-поток: WASAPI shared mode + event callbacks, loopback/mic/process-loopback, `swr` → 48 кГц стерео float, громкость, PTT/мьют, AAC-энкодер на источник, IMMNotificationClient → перезапуск источников, уровни dBFS |
| PacketPool | `src/media/PacketPool.*` | пул переиспользуемых `Packet` (shared_ptr с кастомным deleter): объект и ёмкость `data` возвращаются в пул при освобождении последней ссылки; лимиты по умолчанию 64 объекта / 64 МБ; статистика (acquire/reused/released/dropped). Видео‑пакет создаётся из пула в `VideoPipeline` до `NvEncoder::Encode`, аудио‑пакет заворачивается в пул в колбэке `AudioEngine`. `ReplayBuffer::Push(shared_ptr<const Packet>)` и `RecordingSession::Enqueue(shared_ptr<const Packet>)` делят один пакет без копирования; writer читает его как read-only и передаёт ребейзнутые PTS/DTS в `MediaMuxer::Write(pkt, err, pts, dts)`. |
| AacEncoder | `src/media/AacEncoder.*` | AAC-LC (FFmpeg), выравнивание в кадры 1024 сэмпла, обработка разрывов (паддинг хвоста), удаление отрицательного priming-пакета, PTS в микросекундах |
| MediaMuxer | `src/media/MediaMuxer.*` | FFmpeg libavformat: MP4 (fragmented для live / faststart для финальных) и MKV; видеопоток + до 3 аудио-AAC; Annex‑B H.264/HEVC и OBU AV1; `AVFMT_FLAG_FLUSH_PACKETS` |
| MediaRemuxer | `src/media/MediaRemuxer.*` | remux без перекодирования (финализация/восстановление), обрезка по ключевым кадрам, probe, миниатюры (libswscale → BMP) |
| ClipEditor | `src/editor/ClipEditor.*` | модель проекта `ClipEditProject`/`ClipAnnotation` (v3: `speed` 0.25–4, `preservePitch`, `aspect` 0–3, `watermark*`, аннотации text/arrow/rect/ellipse/marker/blur/zoom; JSON `<видео>.sred.json`); `ComputeClipView` — плавный зум на точку поверх кропа; экспорт с зумом через GDI+ `DrawImage`, водяной знак поверх аннотаций; аудио при `speed≠1` и `preservePitch`: FFmpeg `atempo` (abuffer→atempo…→abuffersink), иначе линейный varispeed; `ClipCropGeometry` (центрированный кроп, чётные размеры без апскейла); `DrawAnnotationsBgra`: сначала реальная пиксельзация `Blur`-зон по BGRA (средний цвет блока), затем GDI+ (плашка текста, стрелка, прямоугольник, овал, метка) и hit-testing; `ExportClip`: FFmpeg-декодер, выбор исходного кадра по `outputTime × speed`, `sws_scale` в BGRA, копирование кропа в буфер выходного размера, аннотации по выходному времени, `UpdateSubresource` → `GpuConverter` → `NvEncoder`; аудио: декодирование каждого потока, `swr` → 48 кГц стерео float, при `speed ≠ 1` потоковый линейный ресемплер `DrainSpeed` (varispeed, меняет длительность и тон), `AacEncoder` (до 6 дорожек), `MediaMuxer` MP4 faststart; прогресс/отмена через атомики |
| UpdateChecker | `src/app/UpdateChecker.*` | WinHTTP GET `api.github.com/repos/ppdma/ScreenReplay/releases/latest` и потоковая загрузка ассета; WinHTTP-таймауты, `AV`-независимый разбор JSON; выбор ассета (`setup.exe` для установленной копии, `portable zip` для портативной), проверка размера и SHA-256 (BCrypt) при наличии `digest`; `CompareVersions`/`ParseLatestRelease` — чистые функции с юнит-тестами; авто-поток (первая проверка ~15 с, далее 24 ч), ручная проверка, отмена загрузки; `InstallAndRestart` проверяет `InstallLocation` в реестре (HKLM Uninstall) и запускает `cmd /c ping … & setup.exe /S & start exe` после выхода |
| ReplayBuffer | `src/buffer/*` | кольцевой буфер `StoredPacket`, фоновый поток SSD с очередью на 16 МиБ / 4096 пакетов, вытеснение по PTS с запасом 3 с, сегменты SSD по 8 МиБ (мягкий) / 48 МиБ (жёсткий), выбор ключевого кадра ≤ целевого времени, удержание сегментов снимками |
| RecordingSession | `src/recording/RecordingSession.*` | writer-поток, ограниченная очередь (drop до следующего keyframe), ленивое открытие муксера на первом keyframe, ребейз PTS, сплит по keyframe, финализация (MP4: fragmented→faststart remux; MKV: rename), восстановление `.srpart.*` |
| RecordingManager | `src/recording/RecordingManager.*` | состояние (запись/повторы), жизненный цикл pipeline, конфигурация ReplayBuffer (auto RAM/SSD), фан-аут пакетов, очередь save-заданий с отложенным пост-окном, синхронное сохранение, применение настроек (немедленно/отложенно во время записи) |
| ProcessWatcher | `src/triggers/ProcessWatcher.*` | правила автозапуска (`AppAutoRule`): снимки процессов Toolhelp32 по waitable timer (2 с) только при наличии включённых правил; события `started`/`ended` для процесса правила; нормализация имён (`game` → `game.exe`, нижний регистр); без внедрения в процессы |
| EventTriggerEngine | `src/triggers/*` | интервальный waitable timer, громкость (гистерезис/пауза), внешнее событие `Local\ScreenReplay.Trigger.<name>`, наблюдатель журнала (`ReadDirectoryChangesW` + `FILE_NOTIFY_INFORMATION` + чтение хвоста), пользовательские горячие клавиши |
| HotkeyManager | `src/hotkeys/*` | парсинг/канонизация комбинаций, `RegisterHotKey` на скрытом окне, проверка конфликтов (внутренние + пробная регистрация), PTT через `WH_KEYBOARD_LL` только для чтения назначенной клавиши |
| PerformanceMonitor | `src/perf/*` | `GetSystemTimes`, `GetProcessTimes`, `GetProcessMemoryInfo`, `GlobalMemoryStatusEx`, `GetDiskFreeSpaceEx`, PDH `\GPU Engine(*)\Utilization Percentage` для процесса (engtype VideoEncode / все движки); pull-модель |
| StorageManager | `src/storage/StorageManager.*` | папки сохранения (игры), имена, список видео, лимит диска и удаление старых, санитизация имён, определение активного процесса |
| Screenshot | `src/storage/Screenshot.*` | BitBlt основного монитора → PNG через WIC |
| GalleryManager | `src/gallery/*` | список записей с JSON-кэшем метаданных, сортировки, миниатюры по запросу, обрезка, переименование, удаление, открытие в проводнике/плеере |
| AppCore | `src/app/AppCore.*` | инициализация (лог, настройки, железо, восстановление), хоткеи: `ValidateHotkeySyntax` (синтаксис/дубликаты — жёсткие ошибки, регистрации не трогаются) и `ApplyHotkeys` (снятие своих, независимая регистрация каждой комбинации; занятые другими приложениями попадают в предупреждения и `HotkeyWarnings()`), действия, нотификации, связь триггеров с сохранением повторов, автомат автозапуска по правилам процессов (owned/suppressed) |
| UI | `src/ui/*` | окно, Direct2D-рендер, immediate-mode виджеты (`Ui`; `Line/StrokeEllipse/FillEllipse/FillTriangle` и `DrawImageRect` для кропа/превью), 13 страниц (включая «Автозапуск приложений», «Редактор клипа» и режим захвата окна), трей, автозапуск, единый экземпляр, DPI-awareness, скрытие окна в трей с остановкой таймера; страница редактора `PagesEditor.cpp`: 12-кадровая лента миниатюр (кэш BMP), лента с синей полосой и ползунками (режимы перетаскивания 3 — перемотка, 4/5 — начало/конец, 6 — перемотка из превью), инструменты (7 кнопок, включая «Размытие»), выбор скорости/формата, состояние выделения и фоновая задача `ClipExportJob`; на странице «Горячие клавиши» — кнопка автоподбора свободных комбинаций через `HotkeyManager::Validate` |
| CLI | `src/tools/SrCli.cpp` | `info`, `record`, `replay`, `probe`, `screenshot`, `recover`, `idle`, `windows`, `edit` (экспорт клипа с обрезкой и demo-аннотациями), `update-check` для тестов и диагностики |

## 3. Потоки и синхронизация

| Поток | Кто создаёт | Работа | Ожидание |
|---|---|---|---|
| UI / главный | процесс | окно, D2D, хоткеи (`RegisterHotKey`→WM_HOTKEY), таймер 1 Гц, трей | `GetMessage` |
| VideoPipeline | `VideoPipeline::Start` | захват/конвертация/NVENC/пейсинг | `AcquireNextFrame(timeout≤20 мс)` — ядро блокирует до нового кадра или таймаута; при простое таймаут = остаток до дедлайна. Нет busy-loop |
| AudioEngine | `AudioEngine::Start` | WASAPI + AAC | `WaitForMultipleObjects` на stop/wake/события источников |
| RecordingSession writer | `RecordingSession::Start` | очередь → муксер → финализация | condition_variable |
| Save worker | `RecordingManager::Initialize` | отложенные и мгновенные сохранения повторов | condition_variable (wait_until due) |
| Logger worker | `Logger::Init` | запись строк в файл | condition_variable |
| Update check / download | `UpdateChecker` | проверка GitHub Releases (авто/вручную) и загрузка обновления | WinHTTP-сокет; отдельные потоки, `Shutdown` отменяет загрузку и дожидается |
| Clip export | `App::StartEditorExport` (UI-поток) | декодирование/аннотации/NVENC/AAC в фоне по копии запроса; UI опрашивает прогресс по таймеру 1 Гц | `std::thread`, атомарные `percent/cancel/running`, мьютекс результата; при выходе/смене клипа задача отменяется и join |

Блокировки: `sinksMu` (фан-аут пакетов ↔ создание/останов сессии), `pipeMu` (сериализация start/stop/apply), `ReplayBuffer::mu_` (индекс и очередь SSD), `ReplayBuffer::lifecycleMu_` (очистка и реконфигурация), очередь `RecordingSession` и `saveMu`. Поток захвата не выполняет запись SSD. Файловые операции и ожидание завершения SSD-потока выполняются вне `ReplayBuffer::mu_` и `sinksMu`. Колбэки из рабочих потоков в UI передаются через `PostMessage`.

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

- `Push` в RAM добавляет общую ссылку в кольцо. В режиме SSD он ставит ту же ссылку в очередь. Лимит 16 МиБ учитывает ёмкость payload и размер структур, включая порцию в обработке. Дополнительный предел — 4096 пакетов. Поток SSD записывает порции и публикует метаданные после успешного `fflush`. При переполнении или ошибке записи видео и аудио пропускаются до следующего видеоключевого кадра. Когда он записан, старый непрерывный диапазон заменяется новым. Пакеты обычной записи идут через собственную очередь.
- При очистке SSD-буфера ожидающие пакеты отбрасываются, активная файловая операция завершается перед остановкой потока. Удерживаемые снимками сегменты остаются доступными. Вытеснение по PTS сохраняет запас 3 с, в RAM также учитывается пользовательский байтовый лимит.
- `TakeSnapshot(windowUs, endPtsUs)` в SSD-режиме ждёт до 250 мс, пока поток обработает принятые на момент запроса пакеты. При истечении времени использует уже доступный диапазон. Снимок выбирает последний ключевой кадр перед началом окна либо первый доступный и удерживает ссылки на сегменты.
- Сохранение (save worker): снимок → `MediaMuxer` (MP4 faststart / MKV), extradata = SPS/PPS(/VPS/AV1 seq) из первого keyframe снимка, аудио-дорожки — только реально присутствующие в снимке, PTS ребейзятся на `keyPts`. Файл: `Видео\ScreenReplay\[<Игра>\]ScreenReplay_<Тег>_<дата>.mp4`.
- Триггеры с пост-окном: в момент события `endPtsUs = newestPts + post`, задача ставится с `dueWallUs = now + post`; воркер ждёт `dueWallUs` и делает снимок с `window = pre + post` и `endPtsUs`.

## 7. Надёжность и восстановление

- **ACCESS_LOST** (смена разрешения, блокировка, переключение мониторов): `CaptureEngine::Recover` пересоздаёт `IDXGIOutputDuplication` (до 8 попыток с backoff), затем цепочка конвертер/энкодер пересобирается; ключевой кадр нового энкодера повторяет SPS/PPS, live-муксер продолжает работу; аудио не прерывается.
- **DEVICE_REMOVED/RESET**: полное пересоздание D3D11-устройства и цепочки (до 5 попыток).
- **Ошибка открытия NVENC/неподдерживаемое разрешение**: pipeline останавливается, `StartRecording` возвращает ошибку с текстом NVENC.
- **Аварийное завершение**: live-файл `.srpart.mp4` фрагментирован и содержит `ftyp+moov` в начале; `RecordingSession::RecoverIncompleteFiles` (при старте AppCore и `sr_cli recover`) перемуксирует его в обычный faststart MP4; MKV переименовывается.
- **Диск и очередь**. Обычная запись ограничивает очередь числом пакетов и ёмкостью 64 МиБ. Байтовый счётчик учитывает ёмкость payload и пакет, переданный муксеру. При пропуске видео следующий принятый видеопакет должен быть ключевым. Аудио может поступать в пределах свободной очереди. При ошибке финализации остаётся `.srpart` для восстановления.
- **Аудио**: ошибка чтения/инициализации → перезапуск источников по уведомлению; при смене устройства по умолчанию `IMMNotificationClient::OnDefaultDeviceChanged` будит аудио-поток.

## 8. Настройки и конфигурация

`Settings` (JSON в `%LOCALAPPDATA%\ScreenReplay\settings.json`, в портативном режиме — `<exe>\data\settings.json`): general (включая `autoUpdate`), video, audio, replay, recording, triggers, hotkeys, performance, autoRules. При загрузке значения clamp’ятся; неизвестные кодеки/контейнеры/режимы заменяются безопасными значениями. Сохранение атомарное (`.tmp` + `MoveFileEx(REPLACE_EXISTING|WRITE_THROUGH)`). `AppCore::ApplySettings` сначала валидирует/регистрирует хоткеи (при ошибке — откат), затем сохраняет настройки и применяет их к `RecordingManager`/`EventTriggerEngine`/`GalleryManager`/`PerformanceMonitor`. Во время активной записи несовместимые с текущим потоком изменения откладываются до её остановки (`pipelineNeedsRestart`), несовместимые с записью переключатели (mute, PTT, длительность буфера при том же режиме) применяются сразу.

### Автозапуск приложений (правила процессов)

`AppAutoRule{process, enableReplay, startRecording, enabled}` хранятся в `settings.autoRules`. `ProcessWatcher` нормализует имя процесса (`game` → `game.exe`, нижний регистр, без пути), оставляет первое включённое правило на процесс и держит waitable timer с периодом 2 с только пока набор правил не пуст (без правил поток ждёт события и не потребляет CPU). На каждом тике снимается список процессов (Toolhelp32) и вычисляется разница с предыдущим активным набором: `started`/`ended` для процесса правила. При `ApplyRules` процессы, выпавшие из правил, сразу получают `ended`.

`AppCore` ведёт автомат владения: `autoReplayRules` (активные процессы), `autoReplayOwned` (буфер включён автоматикой и пользователь его не трогал), `autoReplaySuppressed` (пользователь выключил буфер вручную во время игры). Старт процесса: при `!suppressed && !owned && !IsReplayEnabled()` → `ApplyReplayEnabled(true, process)` и `owned = true`. Выход: когда набор активных процессов пуст — `ApplyReplayEnabled(false, process)`, только если `owned`; флаги сбрасываются. Публичный `SetReplayEnabled` (UI/хоткей/трей) выставляет приоритет пользователя: включение → `owned = false, suppressed = false`; выключение при активных правилах → `suppressed = true, owned = false`. Аналогично для записи (`autoRecordRules`, `autoRecordOwned`; ручные `StartRecording`/`StopRecording` снимают владение). Уведомления с префиксом «Автозапуск», событие состояния для UI. `ProcessWatcher::ActiveProcesses()` питает строку статуса на странице «Автозапуск приложений».

### Редактор клипа (0.3.0)

`ClipEditor` не зависит от UI: проект — `ClipEditProject{trimStartSec, trimEndSec, annotations[]}` (координаты нормализованы 0..1 относительно кадра; `size` — пиксели при 1080p; `startSec/endSec` — относительно начала обрезанного клипа; `endSec=0` — до конца). `ExportClip` копирует запрос в рабочий поток: probe исходника, декодирование всех аудиопотоков (до 6) в AAC-пакеты (PTS с 0), затем видео-декодер с `av_seek_frame(BACKWARD)` и выбором самого свежего кадра с PTS ≤ целевого времени (`frameIndex/fps`), `sws_scale` в BGRA с выравниванием строки 256 байт, `DrawAnnotationsBgra` (GDI+ на буфере), загрузка в D3D11-текстуру `D3D11_BIND_RENDER_TARGET|SHADER_RESOURCE`, `GpuConverter` (BGRA→NV12 BT.709) и `NvEncoder`; экстрадата берётся из первого keyframe, `MediaMuxer` открывается после него (faststart MP4) и получает видео и звук в порядке возрастания PTS. Прогресс — `percent` (0..100), отмена — флаг `cancel` (проверяется на каждом кадре; при отмене/ошибке выходной файл удаляется). UI: превью Direct2D (кадр через `Image` + векторы `Ui`), таймлайн, панель инструментов/цветов/текста/размера/тайминга; состояние полей синхронизируется с выбранной аннотацией; проект автосохраняется при изменениях (в конце кадра, когда кнопка мыши отпущена).

### Адаптивный режим NVENC (0.3.0)

В потоке `VideoPipeline` ведутся 5-секундные окна (`adWinStartUs`, `adFrames`, `adDropped`); при `cfg.adaptive`: если `adDropped ≥ 3` и `adDropped/(adFrames+adDropped) ≥ 0.03` и `adaptiveLevel < 3` и с прошлой смены прошло ≥ 12 с — `++adaptiveLevel` и пересборка цепочки (`buildChain` с `AdaptivePresetName(cfg.preset, adaptiveLevel)`), новый энкодер начинает с IDR. Если `adaptiveLevel > 0` и 30 с без пропусков (и ≥ 15 с с прошлой смены) — `--adaptiveLevel` и пересборка. Статистика (`avgQp`, `adaptiveLevel`, `activePreset`) прокидывается в `RecordingState` и UI.

### Автообновление (0.3.0)

`UpdateChecker` — единственный сетевой компонент (WinHTTP, `winhttp.lib`; SHA-256 через `bcrypt.lib`). `Configure(version, downloadDir, statusCallback)` вызывается `AppCore::Initialize`; `StartAutoCheck(enabled, portable)` — фоновый поток: ожидание ~15 с (прерывается событием), затем `DoCheck` каждые 24 ч. `DoCheck` делает GET к GitHub API, `ParseLatestRelease` выбирает ассет по имени версии (`*-setup.exe` или `*-portable-win64.zip`, fallback — первый ассет), сравнивает SemVer-компоненты; при наличии новой версии сразу запускает `DoDownload` (поток загрузки, файл `<asset>.part` → проверка размера и SHA-256 → `MoveFileEx`). Статус (`Idle/Checking/UpToDate/Available/Downloading/ReadyToInstall/Error`, прогресс, сообщение) защищён мьютексом; колбэк в UI идёт через `OnStateChanged` → `PostMessage`. Настройка `general.autoUpdate` (по умолчанию `true`) перезапускает авто-поток только при изменении значения. `InstallAndRestart`: если `ExeDir()` совпадает с `InstallLocation` из `HKLM\Software\Microsoft\Windows\CurrentVersion\Uninstall\ScreenReplay`, запускает `cmd /c ping -n 5 127.0.0.1 >nul & "<setup>" /S & start "" "<app>"`; UI по успеху ставит `PostMessage(WM_APP_EXIT)`. Портативная копия (`portable.flag`) получает zip и кнопку открытия папки. Загрузки хранятся в `<DefaultDataDir>\updates`.

### Захват окна (Windows Graphics Capture)

`CaptureEngine::OpenWindow(hwnd, captureCursor)` устанавливает `windowMode=true`, создаёт D3D11-устройство на адаптере монитора, содержащего окно (`MonitorFromWindow` → `EnumerateDisplays`), и запускает WGC: элемент окна, `IDirect3DDevice` через `CreateDirect3D11DeviceFromDXGIDevice`, пул кадров `CreateFreeThreaded` (3 буфера, BGRA8), подписки `FrameArrived`/`Closed`, сессия с `IsCursorCaptureEnabled` и (при поддержке) `IsBorderRequired(false)`, `StartCapture()`. Обработчик `FrameArrived` не трогает D3D11-контекст: он лишь сохраняет последний кадр в `WgcState::pending` (заменяя предыдущий) и сигналит `event`. Поток пайплайна в `AcquireFrame` ждёт событие, забирает кадр, получает `ID3D11Texture2D` через `IDirect3DDxgiInterfaceAccess`, копирует в `cleanTex` и при изменении размера/формата выставляет `sizeChanged`; `VideoPipeline` в этом случае пересобирает `GpuConverter`+`NvEncoder`. Ручной курсорный оверлей в режиме окна не рисуется (курсор уже в кадре WGC). `RecoverWindow` при потере устройства пересоздаёт устройство, иначе пересоздаёт элемент/пул/сессию (до 8 попыток с backoff). Сборка без C++/WinRT/SDK не содержит WGC-код (`#ifdef SR_HAVE_WGC`), `OpenWindow` возвращает понятную ошибку. CMake подключает `cppwinrt`-заголовки Windows SDK и `windowsapp.lib`.

## 9. Расширяемость

- **Кодеки**: `VideoEncoder` сейчас единственная реализация `NvEncoder`; для AMF/QSV достаточно добавить бэкенд с тем же контрактом (Open/RegisterInputTexture/Encode) и подключить его в `VideoPipeline::buildChain` по результату `HardwareDetector` (`amfRuntimePresent`, `qsvRuntimePresent`).
- **Захват окна**: `CaptureEngine` инкапсулирует источник кадров; WGC-источник должен отдавать D3D11-текстуру того же устройства/формата в `FrameTexture()`.
- **Игровые события**: `EventTriggerEngine` — независимые источники; плагин игры реализует наблюдение за своим API/логом и вызывает `TriggerEvent{source, name, pre, post}`; внешний интерфейс уже доступен через именованное событие Win32.
- **UI**: `Ui` — небольшой immediate-mode слой (кнопки, тумблеры, слайдеры, комбо, поля ввода, сегменты, всплывающие списки); новая страница добавляется методом `DrawXxxPage` и пунктом в `Page`/`kPageNames`.

## 10. Тестируемость

- Ядро не зависит от Win32-окна (кроме `HotkeyManager`/`AppCore`, которые тестируются на скрытом message-only окне).
- Юнит-тесты (`tests/test_*.cpp`, 61 тест) покрывают JSON/настройки (включая `autoUpdate`), ReplayBuffer (RAM, SSD, выравнивание по keyframe, вытеснение, снимки при вытеснении/очистке, сегменты), хоткеи, AAC/муксер/ремюксер/обрезку/миниатюры/пул пакетов, триггеры, галерею, квоты, восстановление, AppCore/автозапуск, конфликты хоткеев с другими приложениями, адаптивный пресет, разбор версий/релиза GitHub и редактор клипа (JSON проекта, скорость/формат, `ClipCropGeometry`, активность аннотаций, GDI+-рендер и hit-testing, пиксельзация размытия, экспорт с обрезкой/аннотациями, а также экспорт 0.5× + 9:16 + размытие через NVENC).
- Интеграционные сценарии (`scripts/integration-test.ps1`, 17 проверок) работают через `sr_cli` на реальном NVENC, включая `edit` (точная обрезка + аннотации и 0.5× + 9:16 + размытие).
- Производительный сценарий (`scripts/perf-bench.ps1`) воспроизводит замеры из docs/PERFORMANCE.md.
