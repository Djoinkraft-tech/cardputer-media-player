#include <M5Cardputer.h>
#include <SPI.h>
#include <SD.h>
#include <esp_timer.h>
#include <vector>
#include <algorithm>

// Пины microSD-карты на M5Stack Cardputer
#define SD_SPI_SCK_PIN  40
#define SD_SPI_MISO_PIN 39
#define SD_SPI_MOSI_PIN 14
#define SD_SPI_CS_PIN   12

// Параметры видео и звука (должны совпадать с FFmpeg)
static constexpr uint32_t VIDEO_FPS         = 15;
static constexpr int64_t  FRAME_INTERVAL_US = 1000000LL / VIDEO_FPS;
static constexpr uint32_t AUDIO_SAMPLE_RATE = 16000;
static constexpr int      AUDIO_CHANNEL     = 0;

// Размеры буферов (~52 КБ RAM)
static constexpr size_t MAX_FRAME_SIZE      = 36 * 1024;
static constexpr size_t READ_BUF_SIZE       = 4096;
static constexpr size_t AUDIO_NUM_BUFFERS   = 3;
static constexpr size_t AUDIO_CHUNK_SAMPLES = 2048;

// Настройки интерфейса браузера (экран 240x135)
static constexpr int VISIBLE_ROWS = 5;
static constexpr int HEADER_H     = 20;
static constexpr int ROW_H        = 19;
static constexpr int FOOTER_Y     = 118;

// Цвета интерфейса (RGB565)
static constexpr uint16_t COL_BG         = 0x0841; // Тёмно-серый фон
static constexpr uint16_t COL_HEADER     = 0x0210; // Тёмно-синяя шапка
static constexpr uint16_t COL_SELECT     = 0x03B5; // Выделенная строка
static constexpr uint16_t COL_FOOTER     = 0x18E3; // Нижняя панель
static constexpr uint16_t COL_DIR_TAG    = 0xFD20; // Оранжевый для [DIR]
static constexpr uint16_t COL_SND_TAG    = 0x07E0; // Зелёный для метки звука
static constexpr uint16_t COL_MUTED_TAG  = 0x8410; // Серый (без звука)

enum AppState {
    STATE_BROWSER,
    STATE_PLAYING
};

struct MenuItem {
    String name;      // Отображаемое имя
    String fullPath;  // Полный путь на SD-карте
    bool   isDir;     // Папка или видеофайл
    bool   isParent;  // Пункт ".." (на уровень выше)
    bool   hasAudio;  // Найдена ли .pcm дорожка для видео
};

// Глобальные буферы
static uint8_t* frameBuf = nullptr;
static uint8_t  readBuf[READ_BUF_SIZE];
static int16_t  audioBuf[AUDIO_NUM_BUFFERS][AUDIO_CHUNK_SAMPLES];

// Состояние приложения и браузера
static AppState              appState     = STATE_BROWSER;
static String                currentDir   = "/";
static std::vector<MenuItem> menuItems;
static int                   selectedIdx  = 0;
static int                   scrollOffset = 0;

// Состояние плеера
static File     videoFile;
static File     audioFile;
static String   currentVideoPath;
static String   currentAudioPath;
static bool     hasAudio        = false;
static size_t   readBufPos      = 0;
static size_t   readBufLen      = 0;
static uint8_t  prevByte        = 0;
static size_t   audioBufIdx     = 0;

static int64_t  startTimeUs     = 0;
static int64_t  pauseStartUs    = 0;
static uint32_t frameCount      = 0;
static uint8_t  volume          = 128; // 0..255

static bool     isPaused        = false;
static bool     isVideoFinished = false;

// Временный HUD поверх видео (например, при смене громкости)
static String   hudText;
static int64_t  hudUntilUs      = 0;

// ==================== УТИЛИТЫ РАБОТЫ С ПУТЯМИ ====================

String joinPath(const String& dir, const String& name) {
    if (dir == "/") return "/" + name;
    return dir + "/" + name;
}

String getParentDir(const String& dir) {
    if (dir == "/" || dir.length() <= 1) return "/";
    int lastSlash = dir.lastIndexOf('/');
    if (lastSlash <= 0) return "/";
    return dir.substring(0, lastSlash);
}

bool isVideoFileName(const String& name) {
    String lower = name;
    lower.toLowerCase();
    return lower.endsWith(".mjpeg") || lower.endsWith(".mjpg");
}

// Ищем подходящий .pcm файл для выбранного видео
String findAudioForVideo(const String& videoPath) {
    int dotPos = videoPath.lastIndexOf('.');
    if (dotPos > 0) {
        String sameNamePcm = videoPath.substring(0, dotPos) + ".pcm";
        if (SD.exists(sameNamePcm)) {
            return sameNamePcm;
        }
    }

    // Резервный вариант: общий audio.pcm в той же папке
    String folder = getParentDir(videoPath);
    String fallbackPcm = joinPath(folder, "audio.pcm");
    if (SD.exists(fallbackPcm)) {
        return fallbackPcm;
    }

    return "";
}

// ==================== ФАЙЛОВЫЙ БРАУЗЕР ====================

void drawBrowser() {
    auto& lcd = M5Cardputer.Display;
    lcd.setTextWrap(false);
    lcd.setTextSize(1);

    // 1. Шапка с текущим путём и громкостью
    lcd.fillRect(0, 0, 240, HEADER_H, COL_HEADER);
    lcd.setTextColor(TFT_WHITE, COL_HEADER);
    lcd.setCursor(6, 6);

    String headerPath = currentDir;
    if (headerPath.length() > 26) {
        headerPath = "..." + headerPath.substring(headerPath.length() - 23);
    }
    lcd.print(headerPath);

    // Индикатор громкости справа в шапке
    int volPct = (volume * 100) / 255;
    char volStr[12];
    snprintf(volStr, sizeof(volStr), "V:%d%%", volPct);
    lcd.setTextColor(TFT_CYAN, COL_HEADER);
    lcd.setCursor(196, 6);
    lcd.print(volStr);

    // 2. Основная область списка
    lcd.fillRect(0, HEADER_H, 240, FOOTER_Y - HEADER_H, COL_BG);

    if (menuItems.empty()) {
        lcd.setTextColor(TFT_LIGHTGREY, COL_BG);
        lcd.setCursor(28, 60);
        lcd.print("No folders or .mjpeg files");
    } else {
        for (int row = 0; row < VISIBLE_ROWS; row++) {
            int idx = scrollOffset + row;
            if (idx >= static_cast<int>(menuItems.size())) break;

            const MenuItem& item = menuItems[idx];
            bool selected = (idx == selectedIdx);
            int y = HEADER_H + 2 + row * ROW_H;
            uint16_t rowBg = selected ? COL_SELECT : COL_BG;

            if (selected) {
                lcd.fillRect(2, y, 232, ROW_H - 1, rowBg);
            }

            // Тег типа элемента
            lcd.setCursor(6, y + 5);
            if (item.isParent) {
                lcd.setTextColor(TFT_CYAN, rowBg);
                lcd.print("[UP] ");
            } else if (item.isDir) {
                lcd.setTextColor(COL_DIR_TAG, rowBg);
                lcd.print("[DIR]");
            } else {
                lcd.setTextColor(item.hasAudio ? COL_SND_TAG : COL_MUTED_TAG, rowBg);
                lcd.print(item.hasAudio ? "[VID]" : "[MUTE]");
            }

            // Имя файла/папки с аккуратной обрезкой
            String label = item.name;
            int maxChars = item.isDir || item.isParent || item.hasAudio ? 28 : 26;
            if (static_cast<int>(label.length()) > maxChars) {
                label = label.substring(0, maxChars - 2) + "..";
            }

            lcd.setTextColor(selected ? TFT_WHITE : TFT_LIGHTGREY, rowBg);
            lcd.setCursor(item.hasAudio || item.isDir || item.isParent ? 42 : 48, y + 5);
            lcd.print(label);
        }

        // Полоса прокрутки справа, если элементов больше 5
        if (static_cast<int>(menuItems.size()) > VISIBLE_ROWS) {
            int barAreaH = FOOTER_Y - HEADER_H - 4;
            int barH = max(12, (barAreaH * VISIBLE_ROWS) / static_cast<int>(menuItems.size()));
            int maxScroll = static_cast<int>(menuItems.size()) - VISIBLE_ROWS;
            int barY = HEADER_H + 2 + ((barAreaH - barH) * scrollOffset) / maxScroll;
            lcd.fillRect(236, HEADER_H + 2, 3, barAreaH, 0x2104);
            lcd.fillRect(236, barY, 3, barH, TFT_CYAN);
        }
    }

    // 3. Нижняя панель с подсказками
    lcd.fillRect(0, FOOTER_Y, 240, 135 - FOOTER_Y, COL_FOOTER);
    lcd.setTextColor(TFT_LIGHTGREY, COL_FOOTER);
    lcd.setCursor(6, FOOTER_Y + 5);
    lcd.print(";/.-Move  OK-Open  DEL-Up  +/-Vol");
}

void loadDirectory(const String& path) {
    currentDir   = path;
    selectedIdx  = 0;
    scrollOffset = 0;
    menuItems.clear();

    // Пункт возврата на уровень выше, если мы не в корне
    if (currentDir != "/") {
        menuItems.push_back({"..", getParentDir(currentDir), true, true, false});
    }

    File dir = SD.open(currentDir);
    if (!dir || !dir.isDirectory()) {
        if (dir) dir.close();
        drawBrowser();
        return;
    }

    std::vector<MenuItem> dirs;
    std::vector<MenuItem> videos;

    while (true) {
        File entry = dir.openNextFile();
        if (!entry) break;

        // Извлекаем чистое имя без пути (работает в ESP32 Core 2.x и 3.x)
        String rawName = String(entry.name());
        int slashPos = rawName.lastIndexOf('/');
        String baseName = (slashPos >= 0) ? rawName.substring(slashPos + 1) : rawName;

        bool isDir = entry.isDirectory();
        entry.close();

        // Пропускаем скрытые и системные файлы Windows/macOS
        if (baseName.length() == 0 || baseName.startsWith(".") ||
            baseName == "System Volume Information") {
            continue;
        }

        String fullPath = joinPath(currentDir, baseName);

        if (isDir) {
            dirs.push_back({baseName, fullPath, true, false, false});
        } else if (isVideoFileName(baseName)) {
            bool audioFound = findAudioForVideo(fullPath).length() > 0;
            videos.push_back({baseName, fullPath, false, false, audioFound});
        }
    }
    dir.close();

    // Сортировка по алфавиту без учёта регистра
    auto alphaSort = [](const MenuItem& a, const MenuItem& b) {
        String la = a.name; la.toLowerCase();
        String lb = b.name; lb.toLowerCase();
        return la < lb;
    };
    std::sort(dirs.begin(), dirs.end(), alphaSort);
    std::sort(videos.begin(), videos.end(), alphaSort);

    // Сначала папки, потом видеофайлы
    menuItems.insert(menuItems.end(), dirs.begin(), dirs.end());
    menuItems.insert(menuItems.end(), videos.begin(), videos.end());

    drawBrowser();
}

// ==================== ВОСПРОИЗВЕДЕНИЕ ВИДЕО И ЗВУКА ====================

void showHud(const String& text, int64_t durationMs = 1200) {
    hudText    = text;
    hudUntilUs = esp_timer_get_time() + durationMs * 1000LL;
}

void drawHudOverlay() {
    if (esp_timer_get_time() >= hudUntilUs) return;

    auto& lcd = M5Cardputer.Display;
    int boxW = static_cast<int>(hudText.length()) * 6 + 12;
    int boxX = 240 - boxW - 4;
    lcd.fillRect(boxX, 4, boxW, 16, TFT_BLACK);
    lcd.drawRect(boxX, 4, boxW, 16, TFT_CYAN);
    lcd.setTextSize(1);
    lcd.setTextColor(TFT_WHITE, TFT_BLACK);
    lcd.setCursor(boxX + 6, 8);
    lcd.print(hudText);
}

void drawPauseBadge() {
    auto& lcd = M5Cardputer.Display;
    lcd.fillRect(75, 52, 90, 28, TFT_BLACK);
    lcd.drawRect(75, 52, 90, 28, TFT_YELLOW);
    lcd.setTextSize(2);
    lcd.setTextColor(TFT_YELLOW, TFT_BLACK);
    lcd.setCursor(85, 59);
    lcd.print("PAUSED");
    lcd.setTextSize(1);
}

void feedAudio() {
    if (!hasAudio || !audioFile || isPaused || isVideoFinished) return;

    while (M5Cardputer.Speaker.isPlaying(AUDIO_CHANNEL) < 2) {
        size_t bytesRead = audioFile.read(
            reinterpret_cast<uint8_t*>(audioBuf[audioBufIdx]),
            AUDIO_CHUNK_SAMPLES * sizeof(int16_t)
        );

        size_t samplesRead = bytesRead / sizeof(int16_t);
        if (samplesRead == 0) break;

        M5Cardputer.Speaker.playRaw(
            audioBuf[audioBufIdx],
            samplesRead,
            AUDIO_SAMPLE_RATE,
            false,
            1,
            AUDIO_CHANNEL,
            false
        );

        audioBufIdx = (audioBufIdx + 1) % AUDIO_NUM_BUFFERS;
    }
}

int32_t readNextJpegFrame() {
    bool   inFrame  = false;
    bool   overflow = false;
    size_t frameLen = 0;

    while (true) {
        if (readBufPos >= readBufLen) {
            readBufLen = videoFile.read(readBuf, READ_BUF_SIZE);
            readBufPos = 0;
            if (readBufLen == 0) return 0; // EOF
        }

        uint8_t b = readBuf[readBufPos++];

        if (!inFrame) {
            if (prevByte == 0xFF && b == 0xD8) {
                inFrame     = true;
                overflow    = false;
                frameBuf[0] = 0xFF;
                frameBuf[1] = 0xD8;
                frameLen    = 2;
            }
        } else {
            if (frameLen < MAX_FRAME_SIZE) {
                frameBuf[frameLen++] = b;
            } else {
                overflow = true;
            }

            if (prevByte == 0xFF && b == 0xD9) {
                prevByte = 0;
                return overflow ? -1 : static_cast<int32_t>(frameLen);
            }
        }

        prevByte = b;
    }
}

void stopPlaybackAndReturnToBrowser() {
    M5Cardputer.Speaker.stop(AUDIO_CHANNEL);
    if (videoFile) videoFile.close();
    if (audioFile) audioFile.close();

    hasAudio        = false;
    isPaused        = false;
    isVideoFinished = false;
    hudUntilUs      = 0;

    appState = STATE_BROWSER;
    drawBrowser();
}

void startVideo(const String& videoPath) {
    M5Cardputer.Speaker.stop(AUDIO_CHANNEL);
    if (videoFile) videoFile.close();
    if (audioFile) audioFile.close();

    currentVideoPath = videoPath;
    currentAudioPath = findAudioForVideo(videoPath);

    videoFile = SD.open(currentVideoPath, FILE_READ);
    if (!videoFile) {
        stopPlaybackAndReturnToBrowser();
        return;
    }

    hasAudio = false;
    if (currentAudioPath.length() > 0) {
        audioFile = SD.open(currentAudioPath, FILE_READ);
        hasAudio  = static_cast<bool>(audioFile);
    }

    readBufPos      = 0;
    readBufLen      = 0;
    prevByte        = 0;
    frameCount      = 0;
    audioBufIdx     = 0;
    isPaused        = false;
    isVideoFinished = false;
    hudUntilUs      = 0;
    appState        = STATE_PLAYING;

    M5Cardputer.Display.fillScreen(TFT_BLACK);

    if (hasAudio) {
        feedAudio();
    }
    startTimeUs = esp_timer_get_time();
}

// ==================== ОБРАБОТКА КЛАВИАТУРЫ ====================

void handleBrowserInput() {
    M5Cardputer.update();
    if (!M5Cardputer.Keyboard.isChange() || !M5Cardputer.Keyboard.isPressed()) {
        return;
    }

    Keyboard_Class::KeysState status = M5Cardputer.Keyboard.keysState();
    bool needRedraw = false;

    // Backspace (DEL) — подняться в родительскую папку
    if (status.del && currentDir != "/") {
        loadDirectory(getParentDir(currentDir));
        return;
    }

    // Enter — открыть папку или запустить видео
    if (status.enter && !menuItems.empty()) {
        const MenuItem& item = menuItems[selectedIdx];
        if (item.isDir) {
            loadDirectory(item.fullPath);
        } else {
            startVideo(item.fullPath);
        }
        return;
    }

    for (auto key : status.word) {
        // Вверх: клавиша ';' (стрелка вверх на Cardputer) или 'w'
        if ((key == ';' || key == 'w' || key == 'W') && !menuItems.empty()) {
            selectedIdx--;
            if (selectedIdx < 0) selectedIdx = static_cast<int>(menuItems.size()) - 1;
            if (selectedIdx < scrollOffset) scrollOffset = selectedIdx;
            if (selectedIdx >= scrollOffset + VISIBLE_ROWS) {
                scrollOffset = selectedIdx - VISIBLE_ROWS + 1;
            }
            needRedraw = true;
        }
        // Вниз: клавиша '.' (стрелка вниз на Cardputer) или 's'
        else if ((key == '.' || key == 's' || key == 'S') && !menuItems.empty()) {
            selectedIdx++;
            if (selectedIdx >= static_cast<int>(menuItems.size())) selectedIdx = 0;
            if (selectedIdx < scrollOffset) scrollOffset = selectedIdx;
            if (selectedIdx >= scrollOffset + VISIBLE_ROWS) {
                scrollOffset = selectedIdx - VISIBLE_ROWS + 1;
            }
            needRedraw = true;
        }
        // Выход на уровень выше по клавише Esc (`)
        else if (key == '`' && currentDir != "/") {
            loadDirectory(getParentDir(currentDir));
            return;
        }
        // Громкость прямо из меню
        else if (key == '=' || key == '+') {
            volume = (volume + 20 > 255) ? 255 : (volume + 20);
            M5Cardputer.Speaker.setVolume(volume);
            needRedraw = true;
        } else if (key == '-') {
            volume = (volume < 20) ? 0 : (volume - 20);
            M5Cardputer.Speaker.setVolume(volume);
            needRedraw = true;
        }
    }

    if (needRedraw) {
        drawBrowser();
    }
}

void handlePlayerInput() {
    M5Cardputer.update();
    if (!M5Cardputer.Keyboard.isChange() || !M5Cardputer.Keyboard.isPressed()) {
        return;
    }

    Keyboard_Class::KeysState status = M5Cardputer.Keyboard.keysState();

    // DEL — стоп и возврат в меню папок
    if (status.del) {
        stopPlaybackAndReturnToBrowser();
        return;
    }

    bool togglePause = status.enter;

    for (auto key : status.word) {
        if (key == '`' || key == 'q' || key == 'Q') {
            stopPlaybackAndReturnToBrowser();
            return;
        } else if (key == ' ') {
            togglePause = true;
        } else if (key == 'r' || key == 'R') {
            startVideo(currentVideoPath);
            return;
        } else if (key == '=' || key == '+') {
            volume = (volume + 20 > 255) ? 255 : (volume + 20);
            M5Cardputer.Speaker.setVolume(volume);
            showHud("VOL " + String((volume * 100) / 255) + "%");
            if (isPaused || isVideoFinished) drawHudOverlay();
        } else if (key == '-') {
            volume = (volume < 20) ? 0 : (volume - 20);
            M5Cardputer.Speaker.setVolume(volume);
            showHud("VOL " + String((volume * 100) / 255) + "%");
            if (isPaused || isVideoFinished) drawHudOverlay();
        }
    }

    if (togglePause && !isVideoFinished) {
        isPaused = !isPaused;
        if (isPaused) {
            pauseStartUs = esp_timer_get_time();
            M5Cardputer.Speaker.stop(AUDIO_CHANNEL);
            drawPauseBadge();
        } else {
            startTimeUs += (esp_timer_get_time() - pauseStartUs);
            if (hasAudio) feedAudio();
        }
    }
}

// ==================== ОСНОВНОЙ ЦИКЛ ====================

void setup() {
    auto cfg = M5.config();
    M5Cardputer.begin(cfg, true);

    M5Cardputer.Display.setRotation(0);
    M5Cardputer.Display.setTextWrap(false);
    M5Cardputer.Speaker.setVolume(volume);

    frameBuf = static_cast<uint8_t*>(malloc(MAX_FRAME_SIZE));
    if (!frameBuf) {
        M5Cardputer.Display.fillScreen(TFT_BLACK);
        M5Cardputer.Display.setTextColor(TFT_RED);
        M5Cardputer.Display.setCursor(20, 60);
        M5Cardputer.Display.print("RAM alloc failed!");
        while (true) delay(1000);
    }

    SPI.begin(SD_SPI_SCK_PIN, SD_SPI_MISO_PIN, SD_SPI_MOSI_PIN, SD_SPI_CS_PIN);
    if (!SD.begin(SD_SPI_CS_PIN, SPI, 25000000)) {
        M5Cardputer.Display.fillScreen(TFT_BLACK);
        M5Cardputer.Display.setTextColor(TFT_RED);
        M5Cardputer.Display.setCursor(20, 50);
        M5Cardputer.Display.println("SD Card Error!");
        M5Cardputer.Display.setTextColor(TFT_WHITE);
        M5Cardputer.Display.setCursor(20, 72);
        M5Cardputer.Display.println("Format FAT32 & restart");
        while (true) delay(1000);
    }

    loadDirectory("/");
}

void loop() {
    if (appState == STATE_BROWSER) {
        handleBrowserInput();
        delay(10);
        return;
    }

    // Режим воспроизведения
    handlePlayerInput();
    if (appState != STATE_PLAYING) return;

    if (isPaused || isVideoFinished) {
        delay(10);
        return;
    }

    feedAudio();

    int32_t frameLen = readNextJpegFrame();
    if (frameLen == 0) {
        isVideoFinished = true;
        M5Cardputer.Speaker.stop(AUDIO_CHANNEL);
        M5Cardputer.Display.fillRect(0, 117, 240, 18, TFT_BLACK);
        M5Cardputer.Display.setTextSize(1);
        M5Cardputer.Display.setTextColor(TFT_GREEN, TFT_BLACK);
        M5Cardputer.Display.setCursor(16, 122);
        M5Cardputer.Display.print("Done!  [R] Replay   [DEL] Menu");
        return;
    }

    int64_t targetTimeUs = static_cast<int64_t>(frameCount) * FRAME_INTERVAL_US;
    int64_t elapsedUs    = esp_timer_get_time() - startTimeUs;

    while (elapsedUs < targetTimeUs && appState == STATE_PLAYING && !isPaused) {
        feedAudio();
        handlePlayerInput();
        delay(1);
        elapsedUs = esp_timer_get_time() - startTimeUs;
    }

    if (appState != STATE_PLAYING || isPaused) return;

    if (frameLen > 0 && (elapsedUs - targetTimeUs) < FRAME_INTERVAL_US) {
        M5Cardputer.Display.drawJpg(frameBuf, static_cast<uint32_t>(frameLen), 0, 0);
        drawHudOverlay();
    }

    frameCount++;
}