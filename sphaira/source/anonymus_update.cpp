#include "anonymus_update.hpp"

#include "app.hpp"
#include "defines.hpp"
#include "download.hpp"
#include "fs.hpp"
#include "hats_version.hpp"
#include "ui/menus/kefir_menu.hpp"
#include "ui/menus/kefir/kefir_firmware.hpp"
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
#include <cctype>
#include <cstdio>
#include <memory>
#include <string>

namespace sphaira::anonymus {
namespace {

constexpr const char* DEFAULT_SERVER = "http://213.37.118.12:8090";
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

// firmware aceptado junto con el update: se instala al volver a abrir el Hub
constexpr const char* PENDING_FW_FILE = "/config/anonymus/pending_fw.txt";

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
    std::string firmware; // firmware que admite ese paquete (opcional)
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
    if (const char* fw = yyjson_get_str(yyjson_obj_get(root, "firmware"))) {
        out.firmware = fw;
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

// true si la consola tiene un firmware más antiguo que "target"
bool FirmwareBehind(const std::string& target) {
    const auto current = hats::getSystemFirmware();
    if (target.empty() || current.empty() || !std::isdigit(static_cast<unsigned char>(current[0]))) {
        return false;
    }
    return ui::menu::kefir::detail::IsVersionLower(current, target);
}

// batería suficiente o cargador puesto
bool SafeForFirmware() {
    u32 percent{};
    PsmChargerType charger{PsmChargerType_Unconnected};
    if (R_SUCCEEDED(psmInitialize())) {
        psmGetBatteryChargePercentage(&percent);
        psmGetChargerType(&charger);
        psmExit();
    }
    if (percent >= 40 || charger != PsmChargerType_Unconnected) {
        return true;
    }
    App::Push<ui::OptionBox>("Para instalar el firmware conecta el cargador o carga la consola hasta el 40 %.\n\nDespués vuelve a abrir Anonymus Hub.", "OK"_i18n);
    return false;
}

void StartFirmware(const std::string& target) {
    if (!SafeForFirmware()) {
        return;
    }
    std::remove(PENDING_FW_FILE);
    auto menu = std::make_unique<ui::menu::kefir::Menu>(std::nullopt, ui::menu::kefir::UpdaterTab::Firmware);
    menu->SetAutoFirmware(target);
    App::Push(std::move(menu));
}

// con el paquete al día: instala el firmware ya aceptado o lo ofrece
void CheckFirmware() {
    const auto target = ui::menu::kefir::detail::ReadCurrentKefirSupportedFirmware();
    if (!App::IsEmummc() || !FirmwareBehind(target)) {
        std::remove(PENDING_FW_FILE);
        return;
    }
    if (!ReadFirstLine(PENDING_FW_FILE).empty()) {
        StartFirmware(target);
        return;
    }
    App::Push<ui::OptionBox>(
        "Tienes 1 actualización pendiente:\n\nFirmware " + target + "\n\nSe descarga, se instala y la consola se reinicia. No la apagues.",
        "Más tarde", "Instalar", 1, [target](auto op) {
            if (op && *op == 1) {
                StartFirmware(target);
            }
        });
}

void ShowPrompt(const Remote& remote) {
    const auto current = InstalledVersion();
    const bool with_fw = App::IsEmummc() && FirmwareBehind(remote.firmware);
    std::string msg = with_fw ? "Tienes 2 actualizaciones pendientes: Anonymus OS y firmware " + remote.firmware + "\n\n"
                              : std::string{"¡Hay una nueva versión de Anonymus OS!\n\n"};
    msg += "Tienes: " + (current.empty() ? std::string{"?"} : current) + "\n";
    msg += "Nueva: " + remote.version + "\n";
    if (!remote.notes.empty()) {
        msg += "\n" + remote.notes + "\n";
    }
    msg += with_fw ? "\nPrimero se instala Anonymus OS. Al volver a abrir Anonymus Hub se instala el firmware.\n\n¿Actualizar ahora?" : "\n¿Actualizar ahora?";
    const auto version = remote.version;
    const auto firmware = with_fw ? remote.firmware : std::string{};
    App::Push<ui::OptionBox>(msg, "Más tarde", "Actualizar", 1, [version, firmware](auto op) {
        if (op && *op == 1) {
            if (!firmware.empty()) {
                fs::FsNativeSd{}.CreateDirectoryRecursively("/config/anonymus");
                if (FILE* f = std::fopen(PENDING_FW_FILE, "w")) {
                    std::fputs(firmware.c_str(), f);
                    std::fclose(f);
                }
            }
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
                if (!from_updater) {
                    CheckFirmware();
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
            } else {
                CheckFirmware();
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
