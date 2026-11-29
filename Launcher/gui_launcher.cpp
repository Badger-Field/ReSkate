#include "gui_internal.h"
#include "install_here.h"
#include "local_game.h"
#include "text_encoding.h"

#include "depot_output.h"
#include "mod_manager.h"
#include "text_encoding.h"
#include "start_maps.h"

#include "Engine/Core/Json/json.h"
#include "Engine/Core/Log/logging.h"
#include "Engine/Core/Platform/launcher_support.h"
#include "Engine/Core/Debug/trace.h"
#include "Engine/Game/Build/supported_build.h"
#include "Engine/Core/Platform/game_instance.h"
#include "Engine/Vfs/mod_catalog.h"

#include <algorithm>
#include <deque>
#include <shellapi.h>

#include <format>
#include <fstream>
#include <stdexcept>

namespace dingosdk::launcher_gui::detail {
namespace {

std::wstring widen(std::string_view value) {
    if (value.empty()) return {};
    const auto length = MultiByteToWideChar(CP_UTF8, 0, value.data(), static_cast<int>(value.size()), nullptr, 0);
    std::wstring output(static_cast<std::size_t>(std::max(length, 0)), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, value.data(), static_cast<int>(value.size()), output.data(), length);
    return output;
}

std::string format_bytes(std::uint64_t bytes) {
    if (bytes >= 1024ull * 1024 * 1024) return std::format("{:.1f} GB", static_cast<double>(bytes) / (1024.0 * 1024 * 1024));
    return std::format("{:.1f} MB", static_cast<double>(bytes) / (1024.0 * 1024));
}

fs::path settings_path(const launcher_app::Session& session) {
    return session.self.parent_path() / L"ReSkateLauncher.settings.json";
}

Settings load_settings(const fs::path& path) {
    Settings settings;
    try {
        std::ifstream input(path, std::ios::binary);
        if (!input) return settings;
        const std::string text{std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
        const auto json = Json::parse(text);
        settings.windowed = json.value("windowed", settings.windowed);
        settings.width = std::clamp(json.value("width", settings.width), 320, 16384);
        settings.height = std::clamp(json.value("height", settings.height), 200, 16384);
        settings.loose_files = json.value("loose_files", settings.loose_files);
        settings.gpu_diagnostics = json.value("gpu_diagnostics", settings.gpu_diagnostics);
        settings.discord_status = json.value("discord_status", settings.discord_status);
        settings.offline = json.value("offline", settings.offline);
        settings.start_map = json.value("start_map", std::string());
        if (const int pool = json.value("map_mesh_pool_mb", 0);
            std::ranges::find(map_mesh_pools, pool) != map_mesh_pools.end())
            settings.map_mesh_pool_mb = pool;
        settings.menu_key = json.value("menu_key", settings.menu_key);
        settings.console_key = json.value("console_key", settings.console_key);
        if (!launcher::bindable_key(static_cast<unsigned>(settings.menu_key)) ||
            !launcher::bindable_key(static_cast<unsigned>(settings.console_key)) ||
            settings.menu_key == settings.console_key) {
            settings.menu_key = static_cast<int>(launcher::default_menu_key);
            settings.console_key = static_cast<int>(launcher::default_console_key);
        }
        const auto level = json.value("log_level", std::string("info"));
        for (std::size_t index = 0; index < log_levels.size(); ++index)
            if (level == log_levels[index]) settings.log_level = static_cast<int>(index);
        settings.arguments = json.value("arguments", std::string());
        if (const int size = json.value("interface_size", settings.interface_size);
            std::ranges::find(interface_sizes, size) != interface_sizes.end())
            settings.interface_size = size;
        settings.parallel_downloads = std::clamp(json.value("parallel_downloads", settings.parallel_downloads), 1, max_parallel_downloads);
        // Keep the original settings key so existing launcher preferences survive.
        settings.keep_open_after_launch = !json.value("close_on_launch", !settings.keep_open_after_launch);
        settings.updates = json.value("updates", settings.updates);
        // Never read back: this edition sends no crash reports or timings (legal/PRIVACY.md).
        settings.crash_reports = false;
        settings.performance_timings = false;
        settings.prereleases = json.value("prereleases", settings.prereleases);
        settings.steam_username = json.value("steam_username", std::string());
        settings.steam_remember = json.value("steam_remember", settings.steam_remember);
        settings.steam_prefer_code = json.value("steam_prefer_code", settings.steam_prefer_code);
        // This edition's own documents: an agreement to upstream's (accepted_*_version) does not count.
        settings.accepted_privacy = json.value("accepted_badger_privacy_version", settings.accepted_privacy);
        settings.accepted_terms = json.value("accepted_badger_terms_version", settings.accepted_terms);
        settings.announcement_opened = json.value("announcement_opened", settings.announcement_opened);
        // At most 64 categories each, every one a short name.
        const auto categories = [&](const char* key) {
            std::vector<std::string> list;
            if (const auto found = json.find(key); found != json.end() && found->is_array())
                for (const auto& item : *found)
                    if (item.is_string() && !item.get<std::string>().empty() && item.get<std::string>().size() <= 64 && list.size() < 64)
                        list.push_back(item.get<std::string>());
            return list;
        };
        settings.mod_categories_only = categories("mod_categories_only");
        settings.mod_categories_hidden = categories("mod_categories_hidden");
        settings.installed_categories_only = categories("installed_categories_only");
        settings.installed_categories_hidden = categories("installed_categories_hidden");
        settings.shader_cache_mods = json.value("shader_cache_mods", std::string());
    } catch (const std::exception& exception) {
        logging::log(logging::Level::warning, logging::Channel::launcher, "Ignoring launcher settings: {}", exception.what());
    }
    return settings;
}

void save_settings(const fs::path& path, const Settings& settings) {
    auto json = Json::object();
    json["windowed"] = settings.windowed;
    json["width"] = settings.width;
    json["height"] = settings.height;
    json["loose_files"] = settings.loose_files;
    json["gpu_diagnostics"] = settings.gpu_diagnostics;
    json["discord_status"] = settings.discord_status;
    json["offline"] = settings.offline;
    json["start_map"] = settings.start_map;
    json["map_mesh_pool_mb"] = settings.map_mesh_pool_mb;
    json["menu_key"] = settings.menu_key;
    json["console_key"] = settings.console_key;
    json["log_level"] = log_levels[static_cast<std::size_t>(settings.log_level)];
    json["arguments"] = settings.arguments;
    json["interface_size"] = settings.interface_size;
    json["parallel_downloads"] = settings.parallel_downloads;
    json["close_on_launch"] = !settings.keep_open_after_launch;
    json["updates"] = settings.updates;
    json["send_crash_reports"] = settings.crash_reports;
    json["performance_timings"] = settings.performance_timings;
    json["prereleases"] = settings.prereleases;
    json["steam_username"] = settings.steam_username;
    json["steam_remember"] = settings.steam_remember;
    json["steam_prefer_code"] = settings.steam_prefer_code;
    json["accepted_badger_privacy_version"] = settings.accepted_privacy;
    json["accepted_badger_terms_version"] = settings.accepted_terms;
    json["announcement_opened"] = settings.announcement_opened;
    json["mod_categories_only"] = settings.mod_categories_only;
    json["mod_categories_hidden"] = settings.mod_categories_hidden;
    json["installed_categories_only"] = settings.installed_categories_only;
    json["installed_categories_hidden"] = settings.installed_categories_hidden;
    json["shader_cache_mods"] = settings.shader_cache_mods;
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    output << json.dump(2) << '\n';
}

// Turns saved settings into the same flags the command line accepts, so both
// paths share parse_launch_options' validation.
launcher::LaunchOptions launch_options(const Settings& settings) {
    std::vector<std::wstring> arguments;
    if (settings.windowed) {
        arguments.push_back(std::format(L"--width={}", settings.width));
        arguments.push_back(std::format(L"--height={}", settings.height));
    }
    if (!settings.loose_files) arguments.emplace_back(L"--no-loose-files");
    if (settings.gpu_diagnostics) arguments.emplace_back(L"--gpu-diagnostics");
    if (!settings.discord_status) arguments.emplace_back(L"--no-discord");
    if (settings.offline) arguments.emplace_back(L"-offline");
    arguments.push_back(std::format(L"--menu-key={}", settings.menu_key));
    arguments.push_back(std::format(L"--console-key={}", settings.console_key));
    arguments.push_back(L"--log-level=" + widen(log_levels[static_cast<std::size_t>(settings.log_level)]));
    if (settings.arguments.find_first_not_of(" \t") != std::string::npos) {
        int count{};
        const auto line = L"skate " + widen(settings.arguments);
        if (auto** split = CommandLineToArgvW(line.c_str(), &count)) {
            for (int index = 1; index < count; ++index) arguments.emplace_back(split[index]);
            LocalFree(split);
        }
    }
    return launcher::parse_launch_options(arguments);
}

// The start map chosen in Settings, as the -map the game is given (empty: San Vansterdam). Read at
// each launch, after the merge: a map whose mod is gone, switched off or left out is not asked for,
// because the game would wait for it for ever; the game then starts in San Vansterdam.
std::wstring start_map_option(const Settings& settings, const fs::path& game_directory) {
    if (settings.start_map.empty()) return {};
    const auto maps = launcher_start_maps::start_maps(game_directory);
    if (const auto* map = launcher_start_maps::find_start_map(maps, settings.start_map)) {
        logging::log(logging::Level::info, logging::Channel::launcher, "Start map: {}{}.", map->name,
            map->mod.empty() ? "" : " (mod " + map->mod + ")");
        return launcher_start_maps::load_arguments(*map);
    }
    logging::log(logging::Level::warning, logging::Channel::launcher,
        "Start map {} is not installed, or its mod is switched off or could not be merged; starting in San Vansterdam.",
        settings.start_map);
    return {};
}

launcher::LaunchOptions launch_options(const Settings& settings, const fs::path& game_directory) {
    auto options = launch_options(settings);
    options.map = start_map_option(settings, game_directory);
    return options;
}

} // namespace

Launcher::Launcher(const launcher_app::Session& session, std::vector<std::wstring> arguments)
    : session_(session), arguments_(std::move(arguments)), settings_(load_settings(settings_path(session))) {
    relaunched_ = std::find(arguments_.begin(), arguments_.end(), L"--reskate-updated") != arguments_.end();
    binaries_ = std::find(arguments_.begin(), arguments_.end(), L"--no-update") == arguments_.end();
}

Launcher::~Launcher() {
    cancel();
    if (worker_.joinable()) worker_.join();
}

State Launcher::snapshot() {
    std::lock_guard lock(mutex_);
    return state_;
}

void Launcher::game_exited(bool seen) {
    game_ = 0;
    launched_ = false;
    if (busy_ || snapshot().phase == Phase::failed) return;
    if (seen) check();
    else fail("Skate closed while it was starting.");
}

void Launcher::save() {
    if (settings_forgotten_) return;
    save_settings(settings_path(session_), settings_);
    // The game inherits the launcher's environment, so this reaches the next launch; the
    // launcher's own crash reporting follows the setting from its next start.
    SetEnvironmentVariableW(L"RESKATE_CRASH_REPORTING", settings_.crash_reports ? L"1" : L"0");
    SetEnvironmentVariableW(L"RESKATE_TRACING", settings_.performance_timings ? L"1" : L"0");
    SetEnvironmentVariableW(L"RESKATE_MAP_MESH_POOL_MB",
        settings_.map_mesh_pool_mb ? std::to_wstring(settings_.map_mesh_pool_mb).c_str() : nullptr);
}

void Launcher::check_again_if_update_choices_changed() {
    // "Install ReSkate updates" or "Test pre-releases" changed: the update check runs again now,
    // so the release that applies (or keeping the files there are) is offered without a restart.
    // Not while a download, an update or a launch is under way, the game runs, or a merge waits
    // on an answer about mods: the next check or start picks it up then.
    if (settings_.updates == checked_updates_.load() && settings_.prereleases == checked_prereleases_.load()) return;
    if (busy_ || launched_) return;
    const auto phase = snapshot().phase;
    if (phase == Phase::ready || phase == Phase::update_available || phase == Phase::game_missing ||
        phase == Phase::game_outdated || phase == Phase::failed)
        check();
}

template<class Task> void Launcher::start(Task task) {
    if (busy_) return;
    if (worker_.joinable()) worker_.join();
    busy_ = true;
    cancel_ = false;
    worker_ = std::thread([this, task] {
        try { task(); }
        catch (const std::exception& exception) { fail(exception.what()); }
        busy_ = false;
    });
}

void Launcher::check() { start([this] { run_check(); }); }
void Launcher::install_here() {
    start([this] {
        fs::path target;
        {
            std::lock_guard lock(mutex_);
            target = state_.install_target;
        }
        set(Phase::checking, "Updating ReSkate", "Copying it into " + launcher_text::utf8(target.wstring()));
        handoff_ = launcher_app::install_into(target, session_.self.parent_path()); // start() reports a failure
        restart_ = true; // the launcher in ReSkate's folder takes over
    });
}
void Launcher::apply_updates() { start([this] { run_updates(); }); }

void Launcher::download(bool validate, bool qr, std::string password, bool console) {
    {
        std::lock_guard lock(mutex_);
        wipe(password_);
        password_ = std::move(password);
        qr_login_ = qr;
        console_login_ = console;
    }
    // Data of another build is put right by checking every file, not only fetching what is missing.
    const bool verify = validate || launcher_app::game_data_mismatched(session_.paths);
    start([this, verify] { run_download(verify); });
}

void Launcher::copy_game(fs::path source) { start([this, source] { run_copy(source); }); }

void Launcher::play() { start([this] { run_play(); }); }

void Launcher::cancel() {
    cancel_ = true;
    answered_.notify_all();
}

void Launcher::answer(std::optional<std::string> value) {
    std::lock_guard lock(mutex_);
    if (answer_) wipe(*answer_);
    answer_ = std::move(value);
    if (!answer_) cancel_ = true;
    has_answer_ = true;
    answered_.notify_all();
}

void Launcher::restart() {
    if (!handoff_.empty()) {
        launcher_app::relaunch(handoff_, {});
        return;
    }
    auto arguments = arguments_;
    if (!settings_restart_ && std::find(arguments.begin(), arguments.end(), L"--reskate-updated") == arguments.end())
        arguments.emplace_back(L"--reskate-updated");
    launcher_app::relaunch(session_.self, arguments);
}

void Launcher::wipe(std::string& value) {
    SecureZeroMemory(value.data(), value.size());
    value.clear();
}

std::optional<std::string> Launcher::prompt(const update::Prompt& prompt) {
    std::unique_lock lock(mutex_);
    // Use the password from the sign-in panel once; ask again only if Steam re-asks.
    if (prompt.kind == update::PromptKind::password && !password_.empty()) {
        auto password = std::move(password_);
        password_.clear();
        return password;
    }
    state_.prompt = prompt;
    has_answer_ = false;
    answered_.wait(lock, [this] { return has_answer_ || cancel_; });
    state_.prompt.reset();
    if (cancel_) return std::nullopt;
    auto value = std::move(answer_);
    answer_.reset();
    return value;
}

fs::path Launcher::mods_data_root() const {
    // The game resolves -dataPath against its own folder (engine_data_root);
    // the same argument can be typed into Settings, so follow it here too.
    const auto& extra = settings_.arguments;
    const auto found = extra.find("-dataPath");
    if (found == std::string::npos) return session_.paths.directory;
    auto rest = std::string_view(extra).substr(found + 9);
    if (!rest.empty() && (rest.front() == '=' || rest.front() == ' ')) rest.remove_prefix(1);
    while (!rest.empty() && rest.front() == ' ') rest.remove_prefix(1);
    const auto end = rest.find_first_of(" 	");
    const auto value = rest.substr(0, end);
    if (value.empty()) return session_.paths.directory;
    std::error_code error;
    const auto root = fs::weakly_canonical(session_.paths.directory / wide(value), error);
    return error ? session_.paths.directory / wide(value) : root;
}

void Launcher::play_anyway() {
    ignore_mod_problems_ = true;
    play();
}

void Launcher::dismiss_mod_problems() {
    std::lock_guard lock(mutex_);
    if (state_.phase != Phase::mods_broken) return;
    state_.phase = Phase::ready;
    state_.status = "Ready to skate";
    state_.detail = "Some mods are switched off or will not load.";
    state_.mod_problems.clear();
}

void Launcher::set(Phase phase, std::string status, std::string detail, float progress) {
    std::lock_guard lock(mutex_);
    state_.phase = phase;
    state_.status = std::move(status);
    state_.detail = std::move(detail);
    state_.progress = progress;
}

void Launcher::set_progress(std::string detail, float progress) {
    std::lock_guard lock(mutex_);
    state_.detail = std::move(detail);
    state_.progress = progress;
}

void Launcher::fail(const std::string& message) {
    logging::write(logging::Level::error, logging::Channel::launcher, message);
    std::lock_guard lock(mutex_);
    state_.phase = Phase::failed;
    state_.status = message;   // raw: the STATUS tile explains it and can copy it
    state_.detail.clear();
    state_.progress = -1;
    state_.qr.clear();
}

std::optional<update::Config> Launcher::config() {
    std::lock_guard lock(mutex_);
    return state_.config;
}

update::Progress Launcher::progress_for(std::string label) {
    return [this, label](std::uint64_t received, std::uint64_t total) {
        set_progress(std::format("{}  {} of {}", label, format_bytes(received), format_bytes(total)),
            total ? static_cast<float>(static_cast<double>(received) / static_cast<double>(total)) : -1.0f);
    };
}

bool Launcher::launcher_outdated(const update::Config& config) const {
    return !relaunched_ && !config.launcher.url.empty() && !update::file_matches(session_.self, config.launcher);
}

bool Launcher::runtime_outdated(const update::Config& config) const {
    return !config.runtime.url.empty() && !update::file_matches(session_.paths.dll, config.runtime);
}

void Launcher::run_check() {
    checked_updates_ = settings_.updates;
    checked_prereleases_ = settings_.prereleases;
    // ReSkate has a folder of its own, with its own copy of the game (main.cpp refuses Steam's
    // skate. folder). Unzipped somewhere new while ReSkate is already installed in a folder of its
    // own (its shortcut points there): open or update that copy rather than download the game a
    // second time here.
    {
        std::error_code error;
        if (!fs::is_regular_file(session_.paths.game, error)) {
            if (const auto installed = launcher_app::find_installed_reskate(session_.self.parent_path())) {
                // This very build is already there (started again from the download, say): open
                // the installed launcher instead of asking to install it once more.
                if (launcher_app::installed_copy_matches(*installed, session_.self.parent_path())) {
                    set(Phase::checking, "Opening ReSkate", "ReSkate is already installed in " + launcher_text::utf8(installed->wstring()));
                    handoff_ = *installed / L"ReSkateLauncher.exe";
                    restart_ = true;
                    return;
                }
                {
                    std::lock_guard lock(mutex_);
                    state_.install_target = *installed;
                }
                set(Phase::install_here, "Update ReSkate",
                    "ReSkate is installed in:\n" + launcher_text::utf8(installed->wstring()) +
                    "\nThis build replaces the one there; the game, your mods and settings stay.");
                return;
            }
        } else {
            // In ReSkate's folder, beside its copy of the game: the shortcuts (once), and the
            // right-click "Install as ReSkate mod" pointing here.
            launcher_app::make_shortcuts_once(session_.self);
            launcher_app::register_mod_install_verb(session_.self);
        }
    }
    set(Phase::checking, "Checking for updates");
    update::remove_previous_launcher(session_.self);
    auto config = update::fetch_config(settings_.prereleases);
    {
        std::lock_guard lock(mutex_);
        state_.config = config;
    }
    // (Unreachable GitHub: what the last check found stands.)
    if (config) prerelease_available_ = config->prerelease_available;
    const bool newer = config && (launcher_outdated(*config) || runtime_outdated(*config));
    if (newer && update::binary_updates_enabled() && binaries_ && settings_.updates) {
        set(Phase::update_available, "A ReSkate update is ready",
            std::format("{} {} will be downloaded and installed.", config->prerelease ? "Pre-release" : "Version",
                config->runtime.version.empty() ? config->launcher.version : config->runtime.version));
        return;
    }
    set(Phase::checking, "Checking game files");
    if (!launcher_app::game_files_supported(session_.paths)) {
        std::error_code error;
        const bool installed = fs::is_regular_file(session_.paths.game, error);
        // skate. already installed on this PC, as the supported build, is copied from there
        // (GET THE GAME): no Steam account, no download, no update server needed.
        auto local = launcher_app::find_local_games(session_.paths.directory);
        const bool copyable = !local.empty() && local.front().supported;
        const auto where = local.empty() ? std::string() : launcher_text::utf8(local.front().folder.wstring());
        for (const auto& game : local)
            logging::log(logging::Level::info, logging::Channel::launcher, "Found skate. at {} ({}).",
                         launcher_text::utf8(game.folder.wstring()), game.supported ? "the supported build" : "another build");
        if (local.empty())
            logging::log(logging::Level::info, logging::Channel::launcher, "No skate. install found on this PC.");
        {
            std::lock_guard lock(mutex_);
            state_.local_games = std::move(local);
        }
        if (copyable) {
            set(installed ? Phase::game_outdated : Phase::game_missing, "skate. is on this PC",
                "Press INSTALL to copy it from\n" + where + "\ninto ReSkate's folder. Nothing is downloaded, Steam is "
                "not opened, and the game there is left as it is.");
            return;
        }
        if (!config) {
            fail(installed ? "This Skate version is not supported, and the update server could not be reached."
                           : "Skate is not installed here, and the update server could not be reached.");
            return;
        }
        if (!launcher_app::config_matches_build(*config)) {
            fail("This launcher is out of date. Download the latest ReSkate release.");
            return;
        }
        // (Data of another build under a Skate.exe that may itself be right: every file is
        // checked, which download() sees to.)
        if (installed && launcher_app::game_data_mismatched(session_.paths))
            set(Phase::game_outdated, "Game files need verifying",
                "Some of the game's files are missing, damaged or from another version of skate. (Steam updated it, a download "
                "did not finish, or a cloud folder such as OneDrive keeps them online only). "
                "Press DOWNLOAD: every file is checked and only the wrong ones are downloaded.");
        else if (installed) set(Phase::game_outdated, "Steam updated Skate",
            "ReSkate needs the build below. Only the files that differ are downloaded.");
        else set(Phase::game_missing, "Skate is not installed here",
            "Download the build below from Steam, about 14 GB, with an account that owns skate.");
        if (!where.empty()) {
            std::lock_guard lock(mutex_);
            state_.detail += "\nThe skate. in " + where + " is another build than ReSkate supports, so it cannot be copied.";
        }
        return;
    }
    std::error_code error;
    if (!fs::is_regular_file(session_.paths.dll, error)) {
        fail("ReSkate.dll is missing from the game folder.");
        return;
    }
    std::string detail = !config ? "Offline: update check skipped."
        : !settings_.updates ? (newer ? "ReSkate updates are off; keeping your ReSkate files." : "ReSkate updates are off.")
        : "Up to date.";
    if (const auto advice = launcher_app::memory_advice(); !advice.empty()) {
        logging::write(logging::Level::info, logging::Channel::launcher, advice);
        detail += " " + advice;
    }
    set(Phase::ready, "Ready to skate", std::move(detail));
}

void Launcher::run_updates() {
    const auto config = this->config();
    if (!config) return run_check();
    set(Phase::updating, "Updating ReSkate");
    if (runtime_outdated(*config))
        update::replace_file(session_.paths.dll, config->runtime, progress_for("ReSkate.dll"));
    if (launcher_outdated(*config)) {
        update::replace_running_launcher(session_.self, config->launcher, progress_for("Launcher"));
        logging::flush();
        restart_ = true;
        return;
    }
    run_check();
}

void Launcher::run_download(bool validate) {
    const auto config = this->config();
    if (!config) return run_check();
    trace::Scope timing("launcher.game_download", "task");
    timing.tag("mode", validate ? "verify" : "download");
    set(Phase::downloading, "Preparing Steam download", {}, 0);
    const auto depot_downloader = update::ensure_depot_downloader(config->depot_downloader,
        progress_for("DepotDownloader"));
    set(Phase::downloading, "Connecting to Steam");
    DepotOutput output;
    // DepotDownloader's last lines, for the log when the download fails: they say why (the
    // account does not own the game, Steam refused the sign-in, the disk is full), and are
    // otherwise only written at the debug level.
    std::deque<std::string> last_lines;
    update::SteamLogin login;
    login.username = settings_.steam_username;
    login.remember = settings_.steam_remember;
    login.prefer_code = settings_.steam_prefer_code;
    bool console{};
    {
        std::lock_guard lock(mutex_);
        if (qr_login_) login.username.clear();
        console = console_login_;
    }
    if (console)
        set(Phase::downloading, "Finish signing in in the Steam window",
            "A DepotDownloader window has opened. Type your Steam password and any Steam Guard code there.");
    else if (!login.username.empty()) set(Phase::downloading, "Signing in to Steam", login.username);
    const auto code = update::run_depot_downloader(depot_downloader, config->game,
        session_.paths.directory, validate, login, [&](std::string_view line) {
            // DepotDownloader names the account it signs in ("Logging 'name' into Steam3"); the log
            // travels with crash reports, so the name is left out.
            std::string logged(line);
            if (!login.username.empty())
                for (auto at = logged.find(login.username); at != std::string::npos; at = logged.find(login.username, at + 8))
                    logged.replace(at, login.username.size(), "<hidden>");
            logging::write(logging::Level::debug, logging::Channel::launcher, logged);
            // (Not the rows of a QR code, nor each step of the progress.)
            if (!logged.empty() && logged.find('%') == std::string::npos && std::ranges::none_of(logged, [](unsigned char c) { return c >= 0x80; })) {
                if (last_lines.size() >= 40) last_lines.pop_front();
                last_lines.push_back(logged.substr(0, 300));
            }
            output.feed(line);
            std::lock_guard lock(mutex_);
            if (line.find("Use the Steam Mobile App to confirm") != std::string_view::npos) {
                state_.status = "Approve the sign-in in the Steam app";
                state_.detail = "Open Steam on your phone and confirm. Waiting...";
                return;
            }
            if (output.qr_update) {
                state_.qr = *output.qr_update;
                if (state_.qr.empty()) state_.status = "Signed in to Steam";
            }
            if (output.percent) {
                state_.status = validate ? "Verifying Skate" : "Downloading Skate";
                state_.detail = std::format("{:.1f}%  {}", *output.percent, output.file);
                state_.progress = *output.percent / 100.0f;
            } else if (state_.qr.empty() && !output.message.empty() && output.message != state_.detail) {
                state_.detail = output.message;
            }
        }, [this](const update::Prompt& prompt) { return this->prompt(prompt); }, cancel_, console);
    {
        std::lock_guard lock(mutex_);
        state_.qr.clear();
        state_.prompt.reset();
        wipe(password_);
    }
    if (cancel_) {
        timing.tag("cancelled", "true");
        run_check();
        std::lock_guard lock(mutex_);
        state_.detail = "Download cancelled. It will resume where it stopped.";
        return;
    }
    if (launcher_app::game_files_supported(session_.paths)) {
        set(Phase::ready, "Ready to skate", "Skate build installed.");
        return;
    }
    timing.fail();
    logging::log(logging::Level::warning, logging::Channel::launcher, "The Steam download did not finish (exit code {}). DepotDownloader's last lines:", code);
    for (const auto& line : last_lines) logging::write(logging::Level::warning, logging::Channel::launcher, "  " + line);
    fail(std::format("The Steam download did not finish (exit code {}). {}", code, output.message));
}

void Launcher::run_copy(const fs::path& source) {
    trace::Scope timing("launcher.game_copy", "task");
    const auto where = launcher_text::utf8(source.wstring());
    const auto& target = session_.paths.directory;
    set(Phase::copying, "Checking the game on this PC", where);
    if (!launcher_app::local_game::looks_like_game(source))
        return fail("The folder " + where + " is not a skate. folder: it has no Skate.exe and Data\\layout.toc.");
    if (launcher_app::local_game::overlapping(source, target))
        return fail("Choose the skate. folder Steam installed, not ReSkate's own folder or one that holds it.");
    if (!launcher_app::game_folder_supported(source)) {
        launcher::SiblingPaths paths;
        paths.directory = source;
        const auto build = launcher_app::game_data_build(paths);
        return fail(std::format("The skate. in {} is not supported by this ReSkate: it is not Steam build {}{}. "
            "Download the supported build with a Steam account instead.", where, supported_build::steam_build_id,
            build.empty() ? std::string() : std::format(" (its data is build {}, ReSkate needs {})", build,
                supported_build::game_data_changelist)));
    }
    const auto plan = launcher_app::local_game::plan_copy(source, target);
    std::error_code error;
    const auto space = fs::space(target, error);
    if (!error && space.available < plan.bytes + (256ull << 20))
        return fail(std::format("Not enough free space to copy skate.: it needs {} and the drive has {} free.",
            format_bytes(plan.bytes), format_bytes(space.available)));
    logging::log(logging::Level::info, logging::Channel::launcher, "Copying skate. from {}: {} files ({}), {} already in place.",
        where, plan.files.size(), format_bytes(plan.bytes), plan.in_place);
    set(Phase::copying, "Copying skate. from this PC", where, 0);
    std::uint64_t done = 0;
    for (const auto& file : plan.files) {
        const auto name = launcher_app::local_game::text(file);
        if (!launcher_app::local_game::copy_one(source / file, target / file, [&](std::uintmax_t bytes) {
                done += bytes;
                set_progress(std::format("{}  {} of {}", name, format_bytes(done), format_bytes(plan.bytes)),
                    plan.bytes ? static_cast<float>(static_cast<double>(done) / static_cast<double>(plan.bytes)) : -1.0f);
            }, cancel_))
            break;
    }
    if (cancel_) {
        timing.tag("cancelled", "true");
        logging::log(logging::Level::info, logging::Channel::launcher, "Copy cancelled after {}; what was copied is kept.",
                     format_bytes(done));
        set(fs::is_regular_file(session_.paths.game, error) ? Phase::game_outdated : Phase::game_missing, "Copy cancelled",
            "What was copied is kept; press INSTALL to carry on from there.");
        return;
    }
    // The same check a finished download gets: Skate.exe, steam_api64.dll and the data's build.
    if (launcher_app::game_files_supported(session_.paths)) {
        logging::log(logging::Level::info, logging::Channel::launcher, "Copy finished: {} copied; the game files are the supported build.",
                     format_bytes(done));
        set(Phase::ready, "Ready to skate", "skate. copied from this PC.");
        return;
    }
    timing.fail();
    logging::log(logging::Level::warning, logging::Channel::launcher, "Copy finished, but the copied files are not the supported build.");
    fail("The copied game is not supported: its files do not match the supported build. Download it with a Steam account instead.");
}

// Shaders the game built for one set of mods, kept in its shader cache and reused by the next launch,
// were found to break the picture once the mods had changed many times: a launch with other mods than
// the last one's (what they give the game's data: launcher_mods::game_data_signature) starts the game
// with its shader cache empty, and it builds the shaders again.
void clear_shader_cache_if_mods_changed(Settings& settings, const std::string& signature) {
    if (signature == settings.shader_cache_mods) return;
    const auto cache = launcher_mods::game_shader_cache();
    const auto failed = launcher_mods::empty_folder(cache);
    if (failed.empty()) {
        logging::log(logging::Level::info, logging::Channel::launcher, "The mods changed since the last launch: the game's shader cache is emptied ({}).",
                     launcher_text::utf8(cache.wstring()));
        settings.shader_cache_mods = signature;
        return;
    }
    // (Tried again at the next launch.)
    for (const auto& line : failed)
        logging::log(logging::Level::warning, logging::Channel::launcher, "The game's shader cache could not be emptied: {}", line);
}

// The merge the game does behind its splash, done here instead, so a mod that
// cannot be merged is a question the launcher can ask rather than a surprise
// three minutes into a loading screen. The game reuses what this builds.
bool Launcher::run_mod_merge() {
    const auto root = mods_data_root();
    std::error_code error;
    if (!fs::is_directory(root / mods::mods_folder, error)) {
        clear_shader_cache_if_mods_changed(settings_, {});
        return true;
    }
    set(Phase::merging, "Preparing mods", "Merging what is installed", 0);
    trace::Scope timing("launcher.mod_merge", "task");
    auto catalog = mods::load_catalog(root, [this](const mods::MergeProgress& progress) {
        set_progress(progress.step, progress.total
            ? static_cast<float>(progress.done) / static_cast<float>(progress.total) : -1.0f);
    });
    timing.tag("mods", std::to_string(catalog.mods.size()));
    timing.tag("mods.excluded", std::to_string(catalog.excluded.size()));
    if (!catalog.issue.empty()) timing.fail();
    for (const auto& note : catalog.notes)
        logging::write(logging::Level::info, logging::Channel::launcher, note);
    for (const auto& warning : catalog.warnings)
        logging::write(logging::Level::warning, logging::Channel::launcher, warning);
    {
        std::vector<launcher_mods::DataMod> data;
        for (const auto& mod : catalog.mods)
            if (mod.provides_layout) data.push_back({mod.name, mod.directory});
        clear_shader_cache_if_mods_changed(settings_, launcher_mods::game_data_signature(data, catalog.variants_in_play));
    }

    std::vector<ModProblem> problems;
    if (!catalog.issue.empty())
        problems.push_back({{}, "The Mods folder", catalog.issue});
    for (const auto& mod : catalog.excluded) {
        // Mods built for another game version say so for themselves, in game and in the mod
        // manager, and a mod left out for a conflict is shown there with the mod it lost to and
        // what to do about it: neither holds up a launch.
        if (!mod.outdated.empty()) continue;
        const auto reason = mod.problems.empty() ? std::string("it could not be merged cleanly") : mod.problems.front();
        if (reason.starts_with("conflicts with ")) continue;
        problems.push_back({mod.name, mod.title.empty() ? mod.name : mod.title, reason});
    }
    if (problems.empty()) return true;
    std::lock_guard lock(mutex_);
    state_.phase = Phase::mods_broken;
    state_.status = problems.size() == 1 ? "A mod could not be merged" : std::format("{} mods could not be merged", problems.size());
    state_.detail.clear();
    state_.progress = -1;
    state_.mod_problems = std::move(problems);
    return false;
}

void Launcher::run_play() {
    // (Before the merge, which would write into the patch the running game reads: game_instance.h.)
    if (game_instance::running(session_.paths.directory)) {
        fail("Skate is already running from this folder. Close it before starting it again.");
        return;
    }
    // Updates and uninstalls the game's Mod Manager could not make while it ran (mod_manager.h),
    // now that nothing holds the mods' files.
    for (const auto& line : launcher_mods::apply_pending(mods_data_root() / mods::mods_folder))
        logging::write(logging::Level::info, logging::Channel::launcher, line);
    if (!ignore_mod_problems_ && !run_mod_merge()) return;
    ignore_mod_problems_ = false;
    set(Phase::launching, "Starting Skate");
    save();
    auto options = launch_options(settings_, session_.paths.directory);
    // The launcher's own command line can request offline mode too.
    if (std::find(arguments_.begin(), arguments_.end(), L"-offline") != arguments_.end() ||
        std::find(arguments_.begin(), arguments_.end(), L"--offline") != arguments_.end())
        options.offline = true;
    // And a map to start on, over one in the saved launch options.
    if (auto arguments = arguments_; true)
        if (auto map = launcher::take_map_option(arguments); !map.empty()) options.map = std::move(map);
    launched_ = false;
    launcher_app::start_game(session_, options, [this](DWORD id) { game_ = id; });
    launched_ = true;
    // Without Steam is a normal way to play, not a fault: say so only when
    // multiplayer would be missing because its library is.
    std::error_code ignored;
    const bool without_steam = options.offline || !launcher_app::steam_signed_in();
    const bool direct_play = std::filesystem::is_regular_file(
        session_.paths.dll.parent_path() / L"GameNetworkingSockets.dll", ignored);
    set(Phase::launching, "Skate is starting", without_steam && !direct_play ?
        "Playing without Steam. Multiplayer needs GameNetworkingSockets.dll beside ReSkate.dll." :
        settings_.keep_open_after_launch ? "The launcher hides while you play and returns when Skate closes." :
        "The launcher closes now; Skate keeps starting on its own.");
}

int saved_interface_size(const launcher_app::Session& session) {
    return load_settings(settings_path(session)).interface_size;
}

} // namespace dingosdk::launcher_gui::detail

namespace dingosdk::launcher_gui {
bool updates_enabled(const launcher_app::Session& session) {
    return detail::load_settings(detail::settings_path(session)).updates;
}
bool prereleases_enabled(const launcher_app::Session& session) {
    return detail::load_settings(detail::settings_path(session)).prereleases;
}
launcher::LaunchOptions saved_launch_options(const launcher_app::Session& session) {
    return detail::launch_options(detail::load_settings(detail::settings_path(session)), session.paths.directory);
}
void apply_crash_report_setting() noexcept {
    try {
        std::wstring path(32768, L'\0');
        const auto length = GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
        if (!length || length >= path.size()) return;
        path.resize(length);
        const auto settings = detail::load_settings(std::filesystem::path(path).parent_path() / L"ReSkateLauncher.settings.json");
        // Opt-in: on only when ticked (RESKATE_NO_CRASH_UPLOAD still stops every upload).
        SetEnvironmentVariableW(L"RESKATE_CRASH_REPORTING", settings.crash_reports ? L"1" : L"0");
        // A RESKATE_TRACING already set (to test with, or to refuse) is left alone.
        if (settings.performance_timings && !GetEnvironmentVariableW(L"RESKATE_TRACING", nullptr, 0))
            SetEnvironmentVariableW(L"RESKATE_TRACING", L"1");
        // A RESKATE_MAP_MESH_POOL_MB already set (to test with) is left alone too.
        if (settings.map_mesh_pool_mb && !GetEnvironmentVariableW(L"RESKATE_MAP_MESH_POOL_MB", nullptr, 0))
            SetEnvironmentVariableW(L"RESKATE_MAP_MESH_POOL_MB", std::to_wstring(settings.map_mesh_pool_mb).c_str());
    } catch (...) {}
}
} // namespace dingosdk::launcher_gui
