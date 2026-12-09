#include "anonymus_update.hpp"

#include "app.hpp"
#include "defines.hpp"
#include "download.hpp"
#include "fs.hpp"
#include "i18n.hpp"
#include "log.hpp"
#include "net.hpp"
#include "threaded_file_transfer.hpp"
#include "utils/utils.hpp"
#include "version_compare.hpp"
#include "ui/error_box.hpp"
#include "ui/option_box.hpp"
#include "ui/progress_box.hpp"

#include <yyjson.h>
#include <cstdio>
#include <memory>
#include <string>

namespace sphaira::anonymus {
namespace {

constexpr const char* DEFAULT_SERVER = "http://213.37.118.12:8080";
constexpr const char* SERVER_FILE = "/config/anonymus/server.txt";
constexpr const char* VERSION_FILE = "/switch/anonymus-updater/version";

constexpr const char* ZIP_PATH = "/anonymus_update.zip";
constexpr const char* STAGING = "/anonymus_update";
constexpr const char* UPDATER_DIR = "/anonymus_update/switch/anonymus-updater";

// aplicaciones de Kefir que Anonymus OS no lleva (igual que el botón de Ultrahand)
constexpr const char* REMOVE_APPS[] = {"/switch/TorrentShopNX", "/switch/pipensx", "/switch/NX-Activity-Log"};

// se descarga ~100 MB y se descomprime al lado: pide margen
constexpr s64 NEED_MB = 400;

bool g_prompted{};

std::string Trim(std::string s) {
    while (!s.empty() && (s.back() == '\n' || s.back() == '\r' || s.back() == ' ' || s.back() == '\t' || s.back() == '/')) {
        s.pop_back();
    }
    size_t i = 0;
    while (i < s.size() && (s[i] == ' ' || s[i] == '\t')) {
        i++;
    }
    return s.substr(i);
}

std::string ReadFirstLine(const char* path) {
    FILE* f = std::fopen(path, "r");
    if (!f) {
        return {};
    }
    char buf[256]{};
    const bool ok = std::fgets(buf, sizeof(buf), f) != nullptr;
    std::fclose(f);
    return ok ? Trim(buf) : std::string{};
}

std::string ServerUrl() {
    auto s = ReadFirstLine(SERVER_FILE);
    if (s.rfind("http://", 0) == 0 || s.rfind("https://", 0) == 0) {
        return s;
    }
    return DEFAULT_SERVER;
}

struct Remote {
    std::string version;
    std::string notes;
};

bool ParseRemote(const std::vector<u8>& data, Remote& out) {
    auto doc = yyjson_read(reinterpret_cast<const char*>(data.data()), data.size(), YYJSON_READ_NOFLAG);
    if (!doc) {
        return false;
    }
    auto root = yyjson_doc_get_root(doc);
    if (const char* v = yyjson_get_str(yyjson_obj_get(root, "version"))) {
        out.version = v;
    }
    if (const char* n = yyjson_get_str(yyjson_obj_get(root, "notes"))) {
        out.notes = n;
    }
    yyjson_doc_free(doc);
    return !out.version.empty();
}

bool EnoughSpace() {
    s64 free{};
    if (R_FAILED(fs::FsNativeSd{}.GetFreeSpace("/", &free)) || free <= 0 || free >= (NEED_MB << 20)) {
        return true;
    }
    App::Push<ui::OptionBox>(
        "No hay espacio suficiente en la tarjeta SD para actualizar Anonymus OS.\n\nLibera al menos " + std::to_string(NEED_MB) + " MB y vuelve a intentarlo.",
        "OK"_i18n);
    return false;
}

Result ReplaceFile(ui::ProgressBox* pbox, fs::FsNativeSd& fs, const fs::FsPath& src, const fs::FsPath& dst) {
    if (!fs.FileExists(src)) {
        R_THROW(Result_AppstoreFailedZipDownload);
    }
    if (fs.FileExists(dst)) {
        R_TRY(fs.DeleteFile(dst));
    }
    pbox->NewTransfer("Copiando " + std::string{dst.s});
    R_TRY(pbox->CopyFile(&fs, src, dst, true));
    R_SUCCEED();
}

// lo mismo que hace el botón "Actualizar Anonymus OS" de Ultrahand, desde aquí
Result DownloadAndStage(ui::ProgressBox* pbox, const std::string& version) {
    fs::FsNativeSd fs;
    R_TRY(fs.GetFsOpenResult());

    if (fs.FileExists(ZIP_PATH)) {
        fs.DeleteFile(ZIP_PATH);
    }
    if (fs.DirExists(STAGING)) {
        R_TRY(fs.DeleteDirectoryRecursively(STAGING));
    }

    pbox->NewTransfer("Descargando Anonymus OS " + version);
    const auto result = curl::Api().ToFile(
        curl::Url{ServerUrl() + "/os/latest.zip"},
        curl::Path{ZIP_PATH},
        curl::OnProgress{pbox->OnDownloadProgressCallback()}
    );
    if (!result.success) {
        if (fs.FileExists(ZIP_PATH)) {
            fs.DeleteFile(ZIP_PATH);
        }
        if (pbox->ShouldExit()) {
            R_THROW(Result_TransferCancelled);
        }
        R_THROW(Result_AppstoreFailedZipDownload);
    }

    R_TRY(fs.CreateDirectoryRecursively(STAGING));
    pbox->NewTransfer("Preparando la actualización...");
    if (const auto rc = thread::TransferUnzipAll(pbox, ZIP_PATH, &fs, STAGING); R_FAILED(rc)) {
        fs.DeleteFile(ZIP_PATH);
        fs.DeleteDirectoryRecursively(STAGING);
        return rc;
    }
    fs.DeleteFile(ZIP_PATH);

    const std::string updater{UPDATER_DIR};
    if (!fs.FileExists(fs::FsPath{updater + "/update.te"})) {
        fs.DeleteDirectoryRecursively(STAGING);
        R_THROW(Result_AppstoreFailedZipDownload);
    }

    for (const auto* app : REMOVE_APPS) {
        if (fs.DirExists(app)) {
            fs.DeleteDirectoryRecursively(app);
        }
    }

    R_TRY(fs.CreateDirectoryRecursively("/bootloader/ini"));
    R_TRY(ReplaceFile(pbox, fs, fs::FsPath{updater + "/update.te"}, "/startup.te"));
    R_TRY(ReplaceFile(pbox, fs, fs::FsPath{updater + "/hekate_ipl_update.ini"}, "/bootloader/hekate_ipl.ini"));
    R_TRY(ReplaceFile(pbox, fs, fs::FsPath{updater + "/!anonymus_updater.ini"}, "/bootloader/ini/!anonymus_updater.ini"));
    R_TRY(fs.Commit());
    R_SUCCEED();
}

void RunUpdate(const std::string& version) {
    if (!EnoughSpace()) {
        return;
    }
    net::RequireConnection([version]() {
        App::Push<ui::ProgressBox>(0, "Actualizando", "Anonymus OS " + version,
            [version](auto pbox) -> Result {
                return DownloadAndStage(pbox, version);
            },
            [version](Result rc) {
                if (R_FAILED(rc)) {
                    if (rc == Result_TransferCancelled) {
                        return;
                    }
                    App::PushErrorBox(rc, "No se pudo descargar Anonymus OS " + version + ". Revisa la conexión con el servidor.");
                    return;
                }
                App::Push<ui::OptionBox>(
                    "Anonymus OS " + version + " descargado.\n\nLa consola se reiniciará para instalarlo. No la apagues mientras sale la pantalla ACTUALIZANDO.",
                    "Más tarde", "Reiniciar e instalar", 1,
                    [](auto op) {
                        if (op && *op == 1) {
                            utils::requestForcedReboot();
                        }
                    });
            });
    });
}

void ShowPrompt(const Remote& remote) {
    const auto current = InstalledVersion();
    std::string msg = "¡Hay una nueva versión de Anonymus OS!\n\n";
    msg += "Tienes: " + (current.empty() ? std::string{"?"} : current) + "\n";
    msg += "Nueva: " + remote.version + "\n";
    if (!remote.notes.empty()) {
        msg += "\n" + remote.notes + "\n";
    }
    msg += "\n¿Actualizar ahora?";
    const auto version = remote.version;
    App::Push<ui::OptionBox>(msg, "Más tarde", "Actualizar", 1, [version](auto op) {
        if (op && *op == 1) {
            RunUpdate(version);
        }
    });
}

void Fetch(std::stop_token token, bool from_updater) {
    curl::Api().ToMemoryAsync(
        curl::Url{ServerUrl() + "/os/latest.json"},
        curl::StopToken{token},
        curl::OnComplete{[from_updater](auto& result) {
            Remote remote;
            if (!result.success || result.code != 200 || !ParseRemote(result.data, remote)) {
                log_write("[Anonymus] no se pudo leer latest.json (code %ld)\n", result.code);
                if (from_updater) {
                    App::Push<ui::OptionBox>("No se pudo conectar con el servidor de Anonymus OS.\n\nComprueba la conexión a internet e inténtalo de nuevo.", "OK"_i18n);
                }
                return true;
            }
            const auto current = InstalledVersion();
            const bool newer = current.empty() || version::IsNewer(current, remote.version);
            log_write("[Anonymus] instalada %s, servidor %s\n", current.c_str(), remote.version.c_str());
            if (newer) {
                ShowPrompt(remote);
            } else if (from_updater) {
                App::Push<ui::OptionBox>("Anonymus OS está al día (versión " + current + ").", "OK"_i18n);
            }
            return true;
        }});
}

} // namespace

bool IsInstalled() {
    return fs::FsNativeSd{}.FileExists(VERSION_FILE);
}

std::string InstalledVersion() {
    return ReadFirstLine(VERSION_FILE);
}

void CheckAndPrompt(std::stop_token token) {
    if (g_prompted || !IsInstalled()) {
        return;
    }
    g_prompted = true;
    Fetch(token, false);
}

void PromptFromUpdater(std::stop_token token) {
    Fetch(token, true);
}

} // namespace sphaira::anonymus
