#include "common/Localization.h"

#include "common/Common.h"

#include <algorithm>
#include <atomic>
#include <unordered_map>
#include <utility>
#include <vector>

namespace sr {

namespace {
std::atomic<int> gLang{0};  // 0 = ru, 1 = en

// Exact translations for the UI strings (Russian source -> English). Dynamic strings additionally use the
// phrase/unit replacements below.
const std::pair<const wchar_t*, const wchar_t*> kDict[] = {
    {L"Главная", L"Home"}, {L"Запись экрана", L"Screen recording"}, {L"Мгновенные повторы", L"Instant replay"},
    {L"Автоматические повторы", L"Auto replay triggers"}, {L"Автозапуск приложений", L"App auto-start"},
    {L"Галерея записей", L"Recording gallery"}, {L"Редактор клипа", L"Clip editor"}, {L"Видео", L"Video"},
    {L"Аудио", L"Audio"}, {L"Горячие клавиши", L"Hotkeys"}, {L"Производительность", L"Performance"},
    {L"Настройки", L"Settings"}, {L"О программе", L"About"},
    // Home
    {L"Состояние записи, мгновенных повторов и производительности", L"Recording, instant replay and performance status"},
    {L"ЗАПИСЬ ЭКРАНА", L"SCREEN RECORDING"}, {L"Запись не активна", L"Recording is off"}, {L"Начать запись", L"Start recording"},
    {L"Остановить запись", L"Stop recording"}, {L"МГНОВЕННЫЙ ПОВТОР", L"INSTANT REPLAY"},
    {L"Мгновенные повторы выключены", L"Instant replay is off"}, {L"Мгновенные повторы включены", L"Instant replay is on"},
    {L"Сохранить повтор", L"Save replay"}, {L"Включить", L"Enable"}, {L"Выключить", L"Disable"},
    {L"Параметры потока", L"Stream settings"}, {L"Кодек", L"Codec"}, {L"Разрешение", L"Resolution"},
    {L"Частота кадров", L"Frame rate"}, {L"Битрейт", L"Bitrate"}, {L"Контроль битрейта", L"Rate control"},
    {L"Производительность", L"Performance"}, {L"Процесс:", L"Process:"}, {L"Пропущенные кадры", L"Dropped frames"},
    {L"Буфер повтора", L"Replay buffer"}, {L"Свободно на диске", L"Disk free"}, {L"Сохранено повторов", L"Replays saved"},
    {L"Запись не активна", L"Recording is off"}, {L"Повторы выключены", L"Replay off"},
    // Common buttons
    {L"Обзор…", L"Browse…"}, {L"Применить", L"Apply"}, {L"Открыть папку", L"Open folder"}, {L"Обновить", L"Refresh"},
    {L"Воспроизвести", L"Play"}, {L"Показать в папке", L"Show in folder"}, {L"Удалить", L"Delete"},
    {L"Переименовать", L"Rename"}, {L"Редактировать клип (точная обрезка и аннотации)", L"Edit clip (exact trim and annotations)"},
    {L"Сохранить проект", L"Save project"}, {L"Экспортировать", L"Export"}, {L"Отменить экспорт", L"Cancel export"},
    {L"← Галерея", L"← Gallery"}, {L"Галерея записей", L"Recording gallery"},
    {L"Сохранённые записи: просмотр, редактор клипа (обрезка и аннотации), быстрая обрезка, переименование и удаление", L"Saved recordings: preview, clip editor (trim and annotations), quick trim, rename and delete"},
    {L"Найдено: ", L"Found: "}, {L"По дате", L"By date"}, {L"По размеру", L"By size"}, {L"По игре", L"By game"}, {L"По имени", L"By name"},
    {L"Выберите запись в списке, чтобы посмотреть детали, воспроизвести или обрезать её.", L"Select a recording to see details, play or trim it."},
    {L"Быстрая обрезка без перекодирования (по ключевым кадрам)", L"Quick lossless trim (keyframe-aligned)"},
    {L"Начало, с", L"Start, s"}, {L"Конец, с", L"End, s"}, {L"Обрезать", L"Trim"}, {L"Новое имя файла (без расширения)", L"New file name (without extension)"},
    // Record page
    {L"Параметры захвата, формат файла, папка сохранения и профиль качества", L"Capture settings, file format, save folder and quality profile"},
    {L"Файл и хранение", L"File and storage"}, {L"Формат файла", L"File format"}, {L"Папка для записей и повторов (пусто = Видео\\ScreenReplay)", L"Folder for recordings and replays (empty = Videos\\ScreenReplay)"},
    {L"Организовать записи по играм", L"Organize recordings by game"}, {L"Показывать уведомления", L"Show notifications"},
    {L"Автоматически удалять старые записи", L"Automatically delete old recordings"},
    {L"Профиль качества", L"Quality profile"}, {L"Режим захвата", L"Capture mode"},
    // Editor
    {L"Редактор клипа", L"Clip editor"}, {L"Просмотр", L"Preview"}, {L"Точная обрезка с перекодированием NVENC, аннотации поверх видео и сохранение проекта рядом с клипом", L"Exact NVENC trim, on-video annotations and project saved next to the clip"},
    {L"Аннотации", L"Annotations"}, {L"Инструмент", L"Tool"}, {L"Выбор", L"Select"}, {L"Текст", L"Text"}, {L"Стрелка", L"Arrow"},
    {L"Прямоугольник", L"Rectangle"}, {L"Овал", L"Ellipse"}, {L"Метка", L"Marker"}, {L"Размытие", L"Blur"}, {L"Зум", L"Zoom"},
    {L"Цвет:", L"Color:"}, {L"Выбрано: ", L"Selected: "}, {L"Текст / подпись", L"Text / label"}, {L"Размер", L"Size"},
    {L"Размер блока", L"Block size"}, {L"Конец, с (0 = конец)", L"End, s (0 = clip end)"}, {L"Удалить аннотацию", L"Delete annotation"},
    {L"Удалить все аннотации", L"Delete all annotations"}, {L"Всего аннотаций: ", L"Annotations: "}, {L" · в текущем кадре: ", L" · visible now: "},
    {L"Аннотация не выбрана. Добавьте новую с помощью инструментов выше или выберите существующую на превью.", L"No annotation selected. Add a new one with the tools above or pick an existing one in the preview."},
    {L"Позиция в клипе (клик по шкале или перетаскивание)", L"Clip position (click or drag the timeline)"}, {L"Позиция в клипе (клик или перетаскивание)", L"Clip position (click or drag)"},
    {L"Обрезка: начало, с", L"Trim: start, s"}, {L"Обрезка: конец, с", L"Trim: end, s"}, {L"Начало здесь", L"Start here"}, {L"Конец здесь", L"End here"},
    {L"Скорость", L"Speed"}, {L"Формат кадра", L"Frame format"}, {L"Исходный", L"Source"}, {L"9:16 вертикальный", L"9:16 vertical"},
    {L"1:1 квадрат", L"1:1 square"}, {L"4:5 вертикальный", L"4:5 vertical"}, {L"Сохранять тон звука при смене скорости", L"Preserve audio pitch when changing speed"},
    {L"Водяной знак", L"Watermark"}, {L"Текст поверх видео во всех кадрах", L"Text overlaid on every frame"}, {L"Текст водяного знака", L"Watermark text"},
    {L"Положение", L"Position"}, {L"Сверху слева", L"Top left"}, {L"Сверху справа", L"Top right"}, {L"Снизу слева", L"Bottom left"}, {L"Снизу справа", L"Bottom right"},
    {L"Прозрачность", L"Opacity"}, {L"Удалить аннотацию", L"Delete annotation"}, {L"Зум", L"Zoom"},
    {L"Плавный зум", L"Smooth zoom"}, {L"Размытие (пикселизация)", L"Blur (pixelation)"}, {L"Метка с номером", L"Numbered marker"},
    {L"Кадр предпросмотра недоступен", L"Preview frame is unavailable"}, {L"Клип не выбран. Откройте галерею и нажмите «Редактировать клип» на нужной записи.", L"No clip selected. Open the gallery and click “Edit clip” on a recording."},
    {L"Перейти в галерею", L"Open gallery"}, {L"Настройки применены", L"Settings applied"}, {L"Действие отменено", L"Undone"}, {L"Действие повторено", L"Redone"},
    // Hotkeys
    {L"Глобальные комбинации работают в играх и на рабочем столе. Все комбинации можно изменить.", L"Global hotkeys work in games and on the desktop. All bindings can be changed."},
    {L"Комбинации", L"Bindings"}, {L"Изменить", L"Change"}, {L"Отмена", L"Cancel"}, {L"Нажмите клавиши…", L"Press keys…"}, {L"не назначено", L"not assigned"},
    {L"Проверка конфликтов", L"Conflict check"}, {L"Подобрать свободные комбинации", L"Pick free combinations"},
    {L"Начать / остановить запись", L"Start / stop recording"}, {L"Сохранить мгновенный повтор", L"Save instant replay"},
    {L"Вкл/выкл мгновенные повторы", L"Toggle instant replay"}, {L"Вкл/выкл микрофон", L"Toggle microphone"},
    {L"Открыть интерфейс", L"Open window"}, {L"Скриншот", L"Screenshot"}, {L"Push-to-Talk (удерживать)", L"Push-to-Talk (hold)"},
    // Settings
    {L"Общие параметры приложения, автозапуск, папки и сброс настроек", L"General application settings, auto-start, folders and reset"},
    {L"Общие", L"General"}, {L"Запускать вместе с Windows", L"Launch with Windows"}, {L"Запускать свёрнутым в системный трей", L"Start minimized to tray"},
    {L"Закрытие окна сворачивает в трей", L"Closing the window minimizes to tray"}, {L"Включать мгновенные повторы при запуске", L"Enable instant replay on launch"},
    {L"Язык интерфейса", L"Interface language"}, {L"Русский", L"Russian"}, {L"English", L"English"},
    {L"Папки", L"Folders"}, {L"Открыть записи", L"Open recordings"}, {L"Открыть логи", L"Open logs"}, {L"Открыть папку настроек", L"Open settings folder"},
    {L"Изменить папку записей и повторов…", L"Change recordings and replays folder…"},
    {L"Обновления", L"Updates"}, {L"Проверять обновления автоматически", L"Check for updates automatically"}, {L"Проверить обновления", L"Check for updates"},
    {L"Установить и перезапустить", L"Install and restart"}, {L"Открыть папку с обновлением", L"Open update folder"}, {L"Отменить загрузку", L"Cancel download"},
    {L"Скачать обновление", L"Download update"}, {L"Повторить загрузку", L"Retry download"}, {L"Сброс", L"Reset"}, {L"Сбросить настройки", L"Reset settings"},
    // Performance / About
    {L"Показатели обновляются раз в секунду и только при открытом окне; в трее фоновые измерения не выполняются.", L"Metrics update once per second, only while the window is visible; no background sampling in tray."},
    {L"Текущие показатели", L"Current metrics"}, {L"CPU (система)", L"CPU (system)"}, {L"Память процесса", L"Process memory"},
    {L"Кодирование", L"Encoding"}, {L"Пресет NVENC · средний QP", L"NVENC preset · average QP"}, {L"Задержка кодирования", L"Encode latency"},
    {L"Графики за последние 2 минуты", L"Last 2 minutes"}, {L"FPS кодирования", L"Encoding FPS"}, {L"Задержка кодирования, мс", L"Encode latency, ms"},
    {L"CPU процесса, %", L"Process CPU, %"}, {L"Настройки производительности", L"Performance settings"},
    // Replay / Triggers / AutoStart / About
    {L"Мгновенные повторы", L"Instant replay"}, {L"Сохранить повтор сейчас", L"Save replay now"}, {L"Длительность буфера", L"Buffer duration"},
    {L"Режим хранения", L"Storage mode"}, {L"Автоматические повторы", L"Auto replay triggers"}, {L"Автозапуск приложений", L"App auto-start"},
    {L"Правила", L"Rules"}, {L"Добавить правило", L"Add rule"}, {L"Добавить процесс вручную (имя .exe)", L"Add process manually (.exe name)"},
    {L"Как это работает", L"How it works"}, {L"О программе", L"About"}, {L"Компоненты и лицензии", L"Components and licenses"}, {L"Система", L"System"},
    {L"Открыть папку логов", L"Open logs folder"}, {L"Открыть папку записей", L"Open recordings folder"},
    // Tray / status
    {L"Запись не активна", L"Recording is off"}, {L"Запись", L"Recording"}, {L"Повторы: ", L"Replay: "}, {L"Микрофон выключен", L"Mute microphone"},
    {L"Готово", L"Ready"}, {L"Открыть ScreenReplay", L"Open ScreenReplay"}, {L"Выход", L"Exit"}, {L"Запись", L"Recording"},
};

const std::pair<const wchar_t*, const wchar_t*> kPhrases[] = {
    {L"версия ", L"version "}, {L"Микрофон выключен", L"Microphone muted"}, {L"Остановить запись", L"Stop recording"},
    {L"Начать запись", L"Start recording"}, {L"Сохранить мгновенный повтор", L"Save instant replay"},
    {L"Открыть ScreenReplay", L"Open ScreenReplay"}, {L"Готово", L"Ready"}, {L"Запись не активна", L"Recording is off"},
    {L"Повторы выключены", L"Replay off"}, {L"Повторы: ", L"Replay: "}, {L"Запись ", L"Recording "},
    {L"Локально · без телеметрии", L"Local · no telemetry"}, {L"текущая версия", L"current version"}, {L"Локально · без телеметрии", L"Local · no telemetry"}, {L"CPU процесса ", L"Process CPU "},
    {L"Загрузка CPU (система)", L"CPU load (system)"}, {L"Видеокодировщик (GPU)", L"Video encoder (GPU)"}, {L"Процесс:", L"Process:"},
    {L"RAM занято: ", L"RAM used: "}, {L"за текущий сеанс", L"this session"}, {L"ошибок нет", L"no errors"}, {L"выкл", L"off"},
    {L"Последние 5 мин сохраняются по горячей клавише без перекодирования", L"Last 5 min saved by hotkey without re-encoding"},
    {L"Загрузка CPU (система)", L"CPU load (system)"}, {L"Настройки сохранены, но: ", L"Settings saved, but: "}, {L"Настройки не применены: ", L"Settings not applied: "},
    {L"Настройки применены", L"Settings applied"}, {L"Не удалось ", L"Failed to "}, {L"Комбинация уже занята другой программой", L"Combination is already used by another application"},
    {L"Комбинация назначена на два действия", L"Combination is assigned to two actions"}, {L"занята другой программой", L"is used by another application"},
    {L"заняты другими программами", L"are used by other applications"}, {L"Сейчас не работают (заняты другими программами): ", L"Currently inactive (used by other applications): "},
    {L"Переназначьте их вручную или нажмите кнопку ниже — свободные комбинации будут подобраны автоматически.", L"Reassign them manually or press the button below to pick free combinations automatically."},
    {L"Клип сохранён: ", L"Clip saved: "}, {L"Экспорт отменён", L"Export cancelled"}, {L"Экспорт клипа запущен…", L"Clip export started…"},
    {L"Отмена экспорта…", L"Cancelling export…"}, {L"Ошибка экспорта: ", L"Export error: "}, {L"Проект сохранён: ", L"Project saved: "},
    {L"Редактор: новый проект", L"Editor: new project"}, {L"Редактор: проект загружен", L"Editor: project loaded"}, {L"Редактор: проект загружен", L"Editor: project loaded"},
    {L"Кадр предпросмотра недоступен", L"Preview frame is unavailable"}, {L"Настройки применены", L"Settings applied"},
    {L" мгновенных повторов", L" instant replay"}, {L"Запись начата", L"Recording started"}, {L"Запись остановлена", L"Recording stopped"},
    {L"Клип сохранён: ", L"Clip saved: "}, {L"Повторы включены", L"Replay enabled"}, {L"Повторы выключены", L"Replay disabled"},
    {L"Мгновенные повторы включены", L"Instant replay enabled"}, {L"Мгновенные повторы выключены", L"Instant replay disabled"},
    {L"Автозапуск", L"Auto-start"}, {L"Микрофон", L"Microphone"}, {L"Экспорт клипа: ", L"Exporting clip: "},
    {L"Позиция", L"Position"}, {L"Длительность после обработки: ", L"Output duration: "}, {L"Обрезка: ", L"Trim: "},
    {L"Размер", L"Size"}, {L"Начало", L"Start"}, {L"Конец", L"End"}, {L"в текущем кадре", L"visible now"}, {L"Всего аннотаций", L"Annotations"},
    {L"Без игры", L"No game"}, {L"Игра: ", L"Game: "}, {L"аудиодорожек: ", L"audio tracks: "},
    {L"файл", L"file"}, {L"Записей пока нет.", L"No recordings yet."}, {L"Редактор", L"Editor"},
};

struct Tables {
    std::unordered_map<std::wstring, std::wstring> exact;
    std::vector<std::pair<std::wstring, std::wstring>> phrases;
};
const Tables& GetTables() {
    static Tables t = [] {
        Tables x;
        for (const auto& kv : kDict) x.exact.emplace(kv.first, kv.second);
        for (const auto& kv : kPhrases) x.phrases.emplace_back(kv.first, kv.second);
        std::sort(x.phrases.begin(), x.phrases.end(), [](const auto& a, const auto& b) { return a.first.size() > b.first.size(); });
        return x;
    }();
    return t;
}

// Unit/word replacements applied to dynamic strings that are not found in the exact dictionary.
void ReplaceAll(std::wstring& s, const std::wstring& from, const std::wstring& to) {
    if (from.empty()) return;
    size_t pos = 0;
    while ((pos = s.find(from, pos)) != std::wstring::npos) {
        s.replace(pos, from.size(), to);
        pos += to.size();
    }
}

std::wstring TranslateDynamic(std::wstring s) {
    const Tables& t = GetTables();
    for (const auto& ph : t.phrases) ReplaceAll(s, ph.first, ph.second);
    static const std::pair<const wchar_t*, const wchar_t*> kUnits[] = {
        {L" кадр/с", L" fps"}, {L" Мбит/с", L" Mbps"}, {L" Кбит/с", L" kbps"}, {L" МБ", L" MB"}, {L" ГБ", L" GB"}, {L" мс", L" ms"},
        {L" сек", L" s"}, {L" мин", L" min"}, {L" тыс.", L"k"}, {L" пакетов", L" packets"}, {L" кадров", L" frames"}, {L" кадр", L" frame"},
        {L" записей", L" recordings"}, {L" аннотаций", L" annotations"}, {L" аудиодорожек", L" audio tracks"}, {L" файлов", L" files"},
        {L" файл", L" file"}, {L" папка", L" folder"}, {L" папку", L" folder"}, {L" папки", L" folders"}, {L" дня", L" d"}, {L" ч", L" h"},
    };
    for (const auto& u : kUnits) ReplaceAll(s, u.first, u.second);
    return s;
}
}  // namespace

void SetUiLanguage(const std::string& code) { gLang.store(code == "en" ? 1 : 0); }
std::string UiLanguage() { return gLang.load() == 1 ? "en" : "ru"; }

std::wstring Tr(const std::wstring& ru) {
    if (gLang.load() == 0 || ru.empty()) return ru;
    const Tables& t = GetTables();
    auto it = t.exact.find(ru);
    if (it != t.exact.end()) return it->second;
    return TranslateDynamic(ru);
}

std::string TrUtf8(const std::string& ru) { return WideToUtf8(Tr(Utf8ToWide(ru))); }

}  // namespace sr
