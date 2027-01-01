#include <Geode/Geode.hpp>
#include <Geode/modify/GJGameLevel.hpp>
#include <Geode/modify/LevelInfoLayer.hpp>
#include <Geode/modify/EditLevelLayer.hpp>
#include <Geode/modify/EditorPauseLayer.hpp>
#include <Geode/modify/PauseLayer.hpp>
#include <Geode/modify/CustomSongWidget.hpp>
#include <Geode/ui/TextInput.hpp>
#include <Geode/ui/Popup.hpp>
#include <Geode/ui/Notification.hpp>
#include <Geode/utils/file.hpp>
#include <Geode/utils/string.hpp>
#include <Windows.h>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <thread>

using namespace geode::prelude;
namespace fs = std::filesystem;

// ---------- saved data ----------

static std::string levelKey(GJGameLevel* level) {
    int id = level->m_levelID.value();
    if (id > 0) return "level-" + std::to_string(id);
    // Levels you made but have not uploaded have no ID, so the name is used
    return "local-" + std::string(level->m_levelName);
}

static matjson::Value loadSong(std::string const& key) {
    return Mod::get()->getSavedValue<matjson::Value>(key);
}

static void saveSong(std::string const& key, matjson::Value const& data) {
    Mod::get()->setSavedValue<matjson::Value>(key, data);
}

static std::string text(matjson::Value const& v, char const* name) {
    return v[name].asString().unwrapOr("");
}

static std::string utf8(fs::path const& p) {
    return geode::utils::string::wideToUtf8(p.wstring());
}

static fs::path fromUtf8(std::string const& s) {
    return fs::path(geode::utils::string::utf8ToWide(s));
}

static fs::path songDir(std::string const& key) {
    return fs::path(Mod::get()->getSaveDir().native()) / "songs" / std::to_string(std::hash<std::string>{}(key));
}

static fs::path toolsDir() {
    return fs::path(Mod::get()->getSaveDir().native()) / "tools";
}

// The file the game should play, or "" to keep the level's normal song
static std::string activeFile(std::string const& key) {
    auto song = loadSong(key);
    if (!song["enabled"].asBool().unwrapOr(false)) return "";
    auto file = text(song, "file");
    std::error_code ec;
    if (file.empty() || !fs::exists(fromUtf8(file), ec)) return "";
    return file;
}

// ---------- running yt-dlp / ffmpeg ----------

// Runs a program with no console window and writes its output to a log file
static bool run(fs::path const& exe, std::wstring const& args, fs::path const& log) {
    SECURITY_ATTRIBUTES sa { sizeof(sa), nullptr, TRUE };
    HANDLE out = CreateFileW(log.wstring().c_str(), GENERIC_WRITE, FILE_SHARE_READ, &sa,
        CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (out == INVALID_HANDLE_VALUE) return false;

    STARTUPINFOW si {};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = out;
    si.hStdError = out;
    PROCESS_INFORMATION pi {};

    std::wstring cmd = L"\"" + exe.wstring() + L"\" " + args;
    BOOL started = CreateProcessW(exe.wstring().c_str(), cmd.data(), nullptr, nullptr, TRUE,
        CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi);
    DWORD code = 1;
    if (started) {
        WaitForSingleObject(pi.hProcess, INFINITE);
        GetExitCodeProcess(pi.hProcess, &code);
        CloseHandle(pi.hProcess);
        CloseHandle(pi.hThread);
    }
    CloseHandle(out);
    return started && code == 0;
}

static std::wstring quoted(fs::path const& p) {
    return L"\"" + p.wstring() + L"\"";
}

static std::string lastError(fs::path const& log) {
    std::ifstream in(log);
    std::string line, found;
    while (std::getline(in, line)) {
        if (line.find("ERROR") != std::string::npos || line.find("Error") != std::string::npos) found = line;
    }
    if (found.empty()) found = "See last-run.log in the tools folder";
    return found.substr(0, 150);
}

static std::string stamp() {
    return std::to_string(std::chrono::system_clock::now().time_since_epoch().count());
}

static bool validLink(std::string const& url) {
    // No spaces or quotes, so nothing extra can be added to the command
    if (url.find_first_of(" \"'\\<>|^\r\n\t") != std::string::npos) return false;
    for (auto prefix : { "https://www.youtube.com/", "https://youtube.com/", "https://youtu.be/",
                         "https://m.youtube.com/", "https://music.youtube.com/" }) {
        if (url.rfind(prefix, 0) == 0) return true;
    }
    return false;
}

// Accepts "75", "75.5" or "1:15". Returns -1 if it is not a time
static double parseTime(std::string const& s) {
    if (s.empty()) return 0;
    double total = 0, part = 0, scale = 0;
    for (char c : s) {
        if (c >= '0' && c <= '9') {
            if (scale > 0) { part += (c - '0') * scale; scale /= 10; }
            else part = part * 10 + (c - '0');
        }
        else if (c == '.' && scale == 0) scale = 0.1;
        else if (c == ':' && scale == 0) { total = (total + part) * 60; part = 0; }
        else return -1;
    }
    return total + part;
}

struct JobResult {
    std::string error; // empty when it worked
    matjson::Value song;
};

// Cuts the original audio so that it begins at `start` seconds
static std::string applyStart(matjson::Value& song, double start, fs::path const& dir) {
    auto original = fromUtf8(text(song, "original"));
    auto output = original;
    if (start > 0) {
        output = dir / ("cut-" + stamp() + ".mp3");
        auto log = toolsDir() / "last-run.log";
        auto args = L"-nostdin -y -ss " + std::to_wstring(start) + L" -i " + quoted(original)
            + L" -c:a libmp3lame -q:a 2 " + quoted(output);
        if (!run(toolsDir() / "ffmpeg.exe", args, log)) return lastError(log);
        std::error_code ec;
        if (!fs::exists(output, ec) || fs::file_size(output, ec) < 2000) {
            return "Start time is past the end of the song";
        }
    }
    song["file"] = utf8(output);
    song["start"] = start;
    return "";
}

static JobResult download(std::string const& url, double start, fs::path const& dir) {
    auto tools = toolsDir();
    auto log = tools / "last-run.log";
    auto id = stamp();

    auto args = std::wstring(L"--ignore-config --no-playlist --socket-timeout 20")
        + L" --no-js-runtimes --js-runtimes " + quoted(fs::path(L"deno:" + (tools / "deno.exe").wstring()))
        + L" --ffmpeg-location " + quoted(tools)
        + L" -x --audio-format mp3 --audio-quality 0 --write-info-json"
        + L" -P " + quoted(dir)
        + L" -o " + geode::utils::string::utf8ToWide(id) + L".%(ext)s"
        + L" -- \"" + geode::utils::string::utf8ToWide(url) + L"\"";

    if (!run(tools / "yt-dlp.exe", args, log)) return { lastError(log), {} };

    auto audio = dir / (id + ".mp3");
    std::error_code ec;
    if (!fs::exists(audio, ec)) return { "No audio file was made", {} };

    auto info = file::readJson(utf8(dir / (id + ".info.json"))).unwrapOr(matjson::Value());
    auto name = text(info, "track");
    if (name.empty()) name = text(info, "title");
    auto author = text(info, "artist");
    if (author.empty()) author = text(info, "uploader");

    matjson::Value song = matjson::makeObject({
        { "name", name.empty() ? std::string("Unknown song") : name },
        { "author", author.empty() ? std::string("Unknown author") : author },
        { "original", utf8(audio) },
        { "enabled", true },
    });
    auto error = applyStart(song, start, dir);
    return { error, song };
}

// ---------- popup ----------

static bool s_busy = false;

class NongPopup : public Popup {
protected:
    std::string m_key;
    geode::Function<void()> m_onChange;
    TextInput* m_link = nullptr;
    TextInput* m_start = nullptr;
    CCLabelBMFont* m_info = nullptr;
    CCLabelBMFont* m_status = nullptr;

    CCLabelBMFont* addLabel(char const* str, char const* font, float y) {
        auto label = CCLabelBMFont::create(str, font);
        m_mainLayer->addChildAtPosition(label, Anchor::Center, { 0.f, y });
        return label;
    }

    void addButton(char const* str, CCPoint pos, geode::Function<void()> action) {
        auto sprite = ButtonSprite::create(str);
        sprite->setScale(.65f);
        auto button = CCMenuItemExt::createSpriteExtra(
            sprite, [action = std::move(action)](CCMenuItemSpriteExtra*) mutable { action(); });
        m_buttonMenu->addChildAtPosition(button, Anchor::Center, pos);
    }

    bool setup(std::string key, geode::Function<void()> onChange) {
        if (!Popup::init(380.f, 270.f)) return false;
        m_key = std::move(key);
        m_onChange = std::move(onChange);
        this->setTitle("YouTube NONG");

        m_link = TextInput::create(260.f, "YouTube link", "chatFont.fnt");
        m_link->setCommonFilter(CommonFilter::Any);
        m_link->setMaxCharCount(200);
        m_mainLayer->addChildAtPosition(m_link, Anchor::Center, { -40.f, 75.f });
        addButton("Paste", { 140.f, 75.f }, [this] {
            m_link->setString(geode::utils::clipboard::read());
        });

        m_start = TextInput::create(150.f, "Start (e.g. 1:15)", "chatFont.fnt");
        m_start->setFilter("0123456789:.");
        m_start->setMaxCharCount(10);
        m_mainLayer->addChildAtPosition(m_start, Anchor::Center, { -40.f, 40.f });
        addButton("Set start", { 100.f, 40.f }, [this] { this->onSetStart(); });

        m_info = addLabel("", "bigFont.fnt", 5.f);
        m_status = addLabel("", "goldFont.fnt", -30.f);

        addButton("Download", { -110.f, -65.f }, [this] { this->onDownload(); });
        addButton("On / Off", { 0.f, -65.f }, [this] { this->onToggle(); });
        addButton("Remove", { 105.f, -65.f }, [this] { this->onRemove(); });
        addButton("Tools folder", { 0.f, -103.f }, [] {
            std::error_code ec;
            fs::create_directories(toolsDir(), ec);
            file::openFolder(utf8(toolsDir()));
        });

        auto song = loadSong(m_key);
        m_link->setString(text(song, "url"));
        auto start = song["start"].asDouble().unwrapOr(0);
        if (start > 0) m_start->setString(fmt::format("{}", start));
        this->refresh();
        return true;
    }

    void refresh() {
        auto song = loadSong(m_key);
        std::string info = "Using the level's normal song";
        std::string status = "";
        if (!text(song, "file").empty()) {
            info = text(song, "name") + " - " + text(song, "author");
            bool on = song["enabled"].asBool().unwrapOr(false);
            status = on ? "Song ID: NONG (on)" : "Song ID: NONG (off)";
        }
        m_info->setString(info.c_str());
        m_info->limitLabelWidth(340.f, .5f, .1f);
        this->setStatus(s_busy ? "Working..." : status);
    }

    void setStatus(std::string const& status) {
        m_status->setString(status.c_str());
        m_status->limitLabelWidth(340.f, .6f, .1f);
    }

    void changed() {
        this->refresh();
        if (m_onChange) m_onChange();
    }

    // Runs `work` on another thread so the game does not freeze
    void startJob(geode::Function<JobResult()> work) {
        s_busy = true;
        this->setStatus("Working...");
        std::thread([work = std::move(work), key = m_key, popup = WeakRef<NongPopup>(this)]() mutable {
            JobResult result;
            try { result = work(); }
            catch (std::exception const&) { result.error = "Something went wrong with the files"; }
            queueInMainThread([result = std::move(result), key = std::move(key), popup = std::move(popup)]() mutable {
                s_busy = false;
                if (result.error.empty()) {
                    saveSong(key, result.song);
                    Notification::create("Song ready!", NotificationIcon::Success)->show();
                }
                else {
                    Notification::create("Song failed", NotificationIcon::Error)->show();
                }
                if (auto self = popup.lock()) {
                    self->changed();
                    if (!result.error.empty()) self->setStatus(result.error);
                }
            });
        }).detach();
    }

    void onDownload() {
        if (s_busy) return;
        std::string url = m_link->getString();
        double start = parseTime(m_start->getString());
        if (!validLink(url)) return this->setStatus("Paste a full https YouTube link");
        if (start < 0) return this->setStatus("Start must look like 75 or 1:15");

        std::error_code ec;
        for (auto name : { "yt-dlp.exe", "ffmpeg.exe", "ffprobe.exe", "deno.exe" }) {
            if (!fs::exists(toolsDir() / name, ec)) {
                fs::create_directories(toolsDir(), ec);
                return this->setStatus(std::string("Missing ") + name + " in Tools folder");
            }
        }
        auto dir = songDir(m_key);
        fs::create_directories(dir, ec);
        this->startJob([url, start, dir] {
            auto result = download(url, start, dir);
            if (result.error.empty()) result.song["url"] = url;
            return result;
        });
    }

    void onSetStart() {
        if (s_busy) return;
        auto song = loadSong(m_key);
        if (text(song, "original").empty()) return this->setStatus("Download a song first");
        double start = parseTime(m_start->getString());
        if (start < 0) return this->setStatus("Start must look like 75 or 1:15");
        this->startJob([song, start, dir = songDir(m_key)]() mutable {
            auto error = applyStart(song, start, dir);
            return JobResult { error, song };
        });
    }

    void onToggle() {
        if (s_busy) return;
        auto song = loadSong(m_key);
        if (text(song, "file").empty()) return this->setStatus("Download a song first");
        song["enabled"] = !song["enabled"].asBool().unwrapOr(false);
        saveSong(m_key, song);
        this->changed();
    }

    void onRemove() {
        if (s_busy) return;
        std::error_code ec;
        fs::remove_all(songDir(m_key), ec);
        saveSong(m_key, matjson::Value::object());
        m_link->setString("");
        m_start->setString("");
        this->changed();
    }

public:
    static NongPopup* create(std::string key, geode::Function<void()> onChange = {}) {
        auto popup = new NongPopup();
        if (popup->setup(std::move(key), std::move(onChange))) {
            popup->autorelease();
            return popup;
        }
        delete popup;
        return nullptr;
    }
};

// ---------- game hooks ----------

// This is what makes the game play your song
class $modify(GJGameLevel) {
    std::string getAudioFileName() {
        auto file = activeFile(levelKey(this));
        if (!file.empty()) return file;
        return GJGameLevel::getAudioFileName();
    }
};

static void showNong(CustomSongWidget* widget, GJGameLevel* level) {
    auto key = levelKey(level);
    if (activeFile(key).empty()) return;
    auto song = loadSong(key);
    auto set = [](CCLabelBMFont* label, std::string const& str, float width) {
        if (!label) return;
        float scale = label->getScale();
        label->setString(str.c_str());
        label->limitLabelWidth(width, scale, .1f);
    };
    set(widget->m_songLabel, text(song, "name"), 200.f);
    set(widget->m_artistLabel, "By: " + text(song, "author"), 180.f);
    set(widget->m_songIDLabel, "SongID: NONG", 180.f);
}

class $modify(CustomSongWidget) {
    void updateSongInfo() {
        CustomSongWidget::updateSongInfo();
        for (auto node = this->getParent(); node; node = node->getParent()) {
            if (auto info = typeinfo_cast<LevelInfoLayer*>(node)) {
                showNong(this, info->m_level);
                break;
            }
        }
    }
};

static void addNongButton(CCNode* layer, CCPoint position, geode::Function<void()> onPress) {
    auto sprite = ButtonSprite::create("NONG");
    sprite->setScale(.6f);
    auto button = CCMenuItemExt::createSpriteExtra(
        sprite, [onPress = std::move(onPress)](CCMenuItemSpriteExtra*) mutable { onPress(); });
    auto menu = CCMenu::create();
    menu->setPosition(position);
    menu->addChild(button);
    menu->setID("nong-menu"_spr);
    layer->addChild(menu, 10);
}

class $modify(NongLevelInfoLayer, LevelInfoLayer) {
    bool init(GJGameLevel* level, bool challenge) {
        if (!LevelInfoLayer::init(level, challenge)) return false;
        if (m_songWidget) showNong(m_songWidget, m_level);

        auto win = CCDirector::get()->getWinSize();
        CCPoint position { win.width / 2 + 205.f, win.height / 2 - 60.f };
        if (m_songWidget) position.y = m_songWidget->getPositionY();
        addNongButton(this, position, [this] {
            NongPopup::create(levelKey(m_level), [layer = WeakRef<LevelInfoLayer>(this)] {
                auto self = layer.lock();
                if (self && self->m_songWidget) self->m_songWidget->updateSongInfo();
            })->show();
        });
        return true;
    }
};

class $modify(EditLevelLayer) {
    bool init(GJGameLevel* level) {
        if (!EditLevelLayer::init(level)) return false;
        addNongButton(this, { 90.f, 30.f }, [this] {
            NongPopup::create(levelKey(m_level))->show();
        });
        return true;
    }
};

class $modify(EditorPauseLayer) {
    bool init(LevelEditorLayer* editor) {
        if (!EditorPauseLayer::init(editor)) return false;
        auto win = CCDirector::get()->getWinSize();
        addNongButton(this, { win.width / 2, 25.f }, [level = Ref<GJGameLevel>(editor->m_level)] {
            NongPopup::create(levelKey(level))->show();
        });
        return true;
    }
};

// The pause menu covers every level you can play, including the main levels
class $modify(PauseLayer) {
    void customSetup() {
        PauseLayer::customSetup();
        auto play = PlayLayer::get();
        if (!play) return;
        auto win = CCDirector::get()->getWinSize();
        addNongButton(this, { win.width / 2, 22.f }, [level = Ref<GJGameLevel>(play->m_level)] {
            NongPopup::create(levelKey(level), [] {
                Notification::create("Exit and re-enter the level to hear the change")->show();
            })->show();
        });
    }
};
