#include "i18n.h"

#include <windows.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cstdio>

namespace {

constexpr std::array<LangInfo, static_cast<size_t>(UiLang::Count)> kLangInfos = {{
    {UiLang::En,     "en",      L"English",  "en", "US", "USA", "en_US"},
    {UiLang::Fr,     "fr",      L"Français", "fr", "FR", "FRA", "fr_FR"},
    {UiLang::De,     "de",      L"Deutsch",  "de", "DE", "DEU", "de_DE"},
    {UiLang::Es,     "es",      L"Español",  "es", "ES", "ESP", "es_ES"},
    {UiLang::It,     "it",      L"Italiano", "it", "IT", "ITA", "it_IT"},
    {UiLang::Ja,     "ja",      L"日本語",    "ja", "JP", "JPN", "ja_JP"},
    {UiLang::ZhHans, "zh-Hans", L"简体中文",  "zh", "CN", "CHN", "zh_CN"},
    {UiLang::ZhHant, "zh-Hant", L"繁體中文",  "zh", "TW", "TWN", "zh_TW"},
    {UiLang::Ko,     "ko",      L"한국어",    "ko", "KR", "KOR", "ko_KR"},
}};

constexpr const wchar_t* kStringsEn[] = {
    // Common
    L"Real Racing 3 PC",
    L"Ready to play",
    L"Missing game files",
    L"Play",
    L"Save",
    L"Reset",
    L"Cancel",
    L"Create",
    L"Reset defaults",
    L"Off",
    L"Default",
    L"Default (legacy)",
    L"Custom",
    L"Unsaved changes",
    L"Settings saved",
    L"Couldn't save settings",
    L"Reset to defaults",

    // Sidebar nav
    L"Display",
    L"Graphics",
    L"Controls",
    L"Files & saves",
    L"Theme",
    L"About",

    // Display tab
    L"Window mode",
    L"Windowed",
    L"Borderless",
    L"Fullscreen",
    L"Resolution",
    L"Fit to screen",
    L"V-Sync",
    L"FPS limit",
    L"Uncapped",
    L"Unlock menu FPS",
    L"Lift the 30 FPS cap in menus",
    L"Show FPS overlay",
    L"Show live FPS and frame time in the corner (F3)",
    L"Mode",
    L"Screenshot",

    // Graphics tab
    L"Resource usage: ",
    L"Low",
    L"Medium",
    L"High",
    L"Very High",
    L"Rendering",
    L"Post-processing",
    L"Quality",
    L"Render scale",
    L"Anisotropic filtering",
    L"Race camera FOV",
    L"Extended draw distance",
    L"(uses more resources)",
    L"Verbose logs",
    L"Online mode",
    L"Connect to custom servers like Project Resurrection",
    L"Discord Rich Presence",
    L"Show what you're playing on your Discord profile",
    L"MSAA",
    L"Post AA",
    L"Scaling filter",
    L"Bilinear",
    L"Bicubic",
    L"Lanczos",
    L"FSR 1.0",
    L"Nearest",
    L"Texture upscale",
    L"Sharpen 1x",
    L"2x Crisp",
    L"2x Smooth",
    L"2x xBR",
    L"Sharpening",
    L"Gamma",
    L"Contrast",
    L"Vibrance",
    L"Tonemap",
    L"Filmic",
    L"Post-processing reset",

    // Controls tab
    L"Keyboard",
    L"Gamepad",
    L"Mouse & Wheel",
    L"Reset keys",
    L"Steering speed",
    L"Steering return",
    L"Smooth pedals",
    L"Input bar (F4)",
    L"Action",
    L"Primary",
    L"Secondary",
    L"Throttle",
    L"Throttle 2",
    L"Brake",
    L"Brake 2",
    L"Steer left",
    L"Steer right",
    L"Camera",
    L"Camera 2",
    L"Look back",
    L"Look back 2",
    L"Pause",
    L"Press key...",
    L"Press key / Del",
    L"Hold Shift while driving for half-lock steering and smooth pedal feathering.",
    L"Buttons & triggers",
    L"Tuning",
    L"Stick deadzone",
    L"Stick sensitivity",
    L"Controller vibration",
    L"Vibrate on curbs, crashes, and off-track driving",
    L"Vibration strength",
    L"A / Cross",
    L"B / Circle",
    L"X / Square",
    L"Y / Triangle",
    L"Menu / Options",
    L"View / Share",
    L"Mouse",
    L"Scroll wheel",
    L"Scroll menus and the garage (Shift for sideways)",
    L"Mouse steering",
    L"Press M or middle-click in a race (Esc unlocks)",
    L"Mouse sensitivity",
    L"Steering wheel & pedals",
    L"Wheel support",
    L"Steer",
    L"Gas",
    L"Brake",
    L"Combined",
    L"Axis %d",
    L"Invert pedals",
    L"Combined pedals",
    L"Wheel deadzone",
    L"Steering linearity",
    L"Press any key",
    L"Press any key (Del to clear)",
    L"%s secondary cleared",
    L"Keys reset",
    L"Gamepad reset",
    L"Mouse & wheel reset",

    // Files & saves + popups
    L"Drop an APK, data folder, or save file here. Each version stays in its own versions/ folder.",
    L"Version",
    L"New",
    L"Open",
    L"Delete",
    L"Android APK",
    L"Browse",
    L"Extract",
    L"Data folder",
    L"Save data",
    L" file",
    L" files",
    L"Import .dat or .zip. Auto-backups run on launch.",
    L"Restore...",
    L"Import save",
    L"Export save",
    L"Save folder",
    L"Screenshots",
    L"Updates",
    L"Auto-update",
    L"Checking...",
    L"Update",
    L"Check now",
    L"Switched to %s",
    L"Created %s",
    L"Click Extract to unpack APK",
    L"Pick an APK file first",
    L"Unpacking APK...",
    L"Ready: %s",
    L"APK unpacked",
    L"Couldn't unpack APK",
    L"Drop an APK, save file, or data folder",
    L"Data folder set",
    L"No .depot folder found",
    L"Version deleted",
    L"Delete failed",
    L"Save imported",
    L"Import failed",
    L"Import complete",
    L"Save exported",
    L"Export failed",
    L"Export complete",
    L"No backups yet",
    L"Save restored",
    L"Restore failed",
    L"Restore complete",
    L"Auto-update on",
    L"Auto-update off",
    L"Checking for updates...",
    L"Update v%s available",
    L"You're up to date (v%s)",
    L"Skipped v%s",
    L"Set up your Android game files first",
    L"Checking...",
    L"Offline",
    L"v%s available",
    L"Up to date",
    L"Pick a Real Racing 3 APK",
    L"Pick your com.ea.games.r3_row folder",
    L"Import save file",
    L"Export save file",
    L"Delete version",
    L"Delete \"%s\"?\n\nThis removes:\n%s\n\nYour other versions won't be touched. Export your save first if you want to keep it.",
    L"Restore save backup",
    L"Restore save backup?\n\n%s\n\nYour current save will be backed up first.",
    L"New version",
    L"Makes a folder in versions/ so this build keeps its own saves and game files.",
    L"e.g. Project Resurrection, RR3 7.6.0, My Mod",
    L"Folder: versions/%s",
    L"Type a name using letters or numbers.",
    L"versions/%s already exists.",
    L"Update available",
    L"Real Racing 3 PC Update",
    L"A new update is ready to install.\nYour saves, settings, and Android files won't be touched.",
    L"Open release on GitHub",
    L"Skip version",
    L"Later",
    L"Update now",
    L"Retry",
    L"Connecting to GitHub...",
    L"Downloading ",
    L"Unpacking update...",
    L"Restarting to install update...",
    L"Installing update...",
    L"Cancelling...",
    L"Update cancelled.",
    L"Update failed.",

    // Theme tab
    L"Dark",
    L"Light",
    L"Teto",
    L"Winter",
    L"This theme will be removed soon",
    L"Dark theme",
    L"Light theme",
    L"Teto theme",
    L"Winter theme",
    L"Language",
    L"Language: %s",

    // About tab
    L"By paithon_xd · Unofficial Windows port of Real Racing 3",
    L"View on GitHub",
    L"Buy Me a Coffee",
    L"Open-source credits",
    L"ARM64 CPU recompiler",
    L"Runs OpenGL ES on Direct3D 11",
    L"Window, audio, keyboard, and controller",
    L"Decompresses APKs, saves, and assets",
    L"C++ utilities used by Dynarmic",
    L"ETC1 texture and PNG decoding",
    L"Real Racing 3 is a trademark of Electronic Arts Inc. No EA game files are included.",

    // Startup loading screen
    L"Preparing game files",
    L"Scanning assets",
    L"Initializing graphics",
    L"Loading libraries",
    L"Initializing engine",
    L"Starting game",
    L"Loading shaders and assets",
};
static_assert(std::size(kStringsEn) == kStrCount, "kStringsEn size mismatch");

constexpr const wchar_t* kStringsFr[] = {
    // Common
    L"Real Racing 3 PC",
    L"Prêt à jouer",
    L"Fichiers du jeu manquants",
    L"Jouer",
    L"Enregistrer",
    L"Réinitialiser",
    L"Annuler",
    L"Créer",
    L"Valeurs par défaut",
    L"Désactivé",
    L"Par défaut",
    L"Par défaut (ancien)",
    L"Personnalisé",
    L"Modifications non enregistrées",
    L"Paramètres enregistrés",
    L"Impossible d'enregistrer",
    L"Paramètres réinitialisés",

    // Sidebar nav
    L"Affichage",
    L"Graphismes",
    L"Commandes",
    L"Fichiers et saves",
    L"Thème",
    L"À propos",

    // Display tab
    L"Mode fenêtre",
    L"Fenêtré",
    L"Sans bordure",
    L"Plein écran",
    L"Résolution",
    L"Ajuster à l'écran",
    L"V-Sync",
    L"Limite FPS",
    L"Illimité",
    L"Débloquer FPS menus",
    L"Supprime la limite de 30 FPS dans les menus",
    L"Compteur FPS",
    L"Affiche les FPS et le temps d'image (F3)",
    L"Mode",
    L"Capture",

    // Graphics tab
    L"Ressources : ",
    L"Faible",
    L"Moyen",
    L"Élevé",
    L"Très élevé",
    L"Rendu",
    L"Post-traitement",
    L"Qualité",
    L"Échelle de rendu",
    L"Filtrage anisotrope",
    L"FOV caméra course",
    L"Distance d'affichage",
    L"(utilise plus de ressources)",
    L"Journaux détaillés",
    L"Mode en ligne",
    L"Connexion aux serveurs comme Project Resurrection",
    L"Discord Rich Presence",
    L"Affiche votre activité sur votre profil Discord",
    L"MSAA",
    L"AA post",
    L"Filtre d'échelle",
    L"Bilinéaire",
    L"Bicubique",
    L"Lanczos",
    L"FSR 1.0",
    L"Plus proche",
    L"Upscaling textures",
    L"Netteté 1x",
    L"2x Net",
    L"2x Lisse",
    L"2x xBR",
    L"Netteté",
    L"Gamma",
    L"Contraste",
    L"Vibrance",
    L"Tonemap",
    L"Filmique",
    L"Post-traitement réinitialisé",

    // Controls tab
    L"Clavier",
    L"Manette",
    L"Souris & Volant",
    L"Réinit. touches",
    L"Vitesse direction",
    L"Retour direction",
    L"Pédales douces",
    L"Barre d'entrée (F4)",
    L"Action",
    L"Principal",
    L"Secondaire",
    L"Accélérateur",
    L"Accél. 2",
    L"Frein",
    L"Frein 2",
    L"Tourner à gauche",
    L"Tourner à droite",
    L"Caméra",
    L"Caméra 2",
    L"Regarder arrière",
    L"Arrière 2",
    L"Pause",
    L"Appuyez...",
    L"Touche / Suppr",
    L"Maintenez Maj en course pour braquer à moitié et doser les pédales.",
    L"Boutons et gâchettes",
    L"Réglages",
    L"Zone morte stick",
    L"Sensibilité stick",
    L"Vibration manette",
    L"Vibre sur les vibreurs, chocs et hors-piste",
    L"Intensité vibration",
    L"A / Croix",
    L"B / Rond",
    L"X / Carré",
    L"Y / Triangle",
    L"Menu / Options",
    L"Vue / Share",
    L"Souris",
    L"Molette",
    L"Défiler menus et garage (Maj pour horizontal)",
    L"Direction souris",
    L"Touche M ou clic molette en course (Échap libère)",
    L"Sensibilité souris",
    L"Volant et pédales",
    L"Support volant",
    L"Dir.",
    L"Gaz",
    L"Frein",
    L"Combiné",
    L"Axe %d",
    L"Inverser pédales",
    L"Pédales combinées",
    L"Zone morte volant",
    L"Linéarité direction",
    L"Appuyez sur une touche",
    L"Une touche (Suppr efface)",
    L"%s secondaire effacé",
    L"Touches réinitialisées",
    L"Manette réinitialisée",
    L"Souris & volant réinitialisés",

    // Files & saves + popups
    L"Déposez un APK, un dossier data ou une sauvegarde ici. Chaque version garde son dossier versions/.",
    L"Version",
    L"Nouv.",
    L"Ouvrir",
    L"Suppr.",
    L"APK Android",
    L"Parcourir",
    L"Extraire",
    L"Dossier data",
    L"Sauvegardes",
    L" fichier",
    L" fichiers",
    L"Import .dat ou .zip. Sauvegardes auto au lancement.",
    L"Restaurer...",
    L"Importer",
    L"Exporter",
    L"Dossier saves",
    L"Captures",
    L"Mises à jour",
    L"Auto-MÀJ",
    L"Vérif...",
    L"Mettre à jour",
    L"Vérifier",
    L"Basculé sur %s",
    L"Créé : %s",
    L"Cliquez sur Extraire pour décompresser l'APK",
    L"Sélectionnez d'abord un fichier APK",
    L"Extraction de l'APK...",
    L"Prêt : %s",
    L"APK extrait",
    L"Impossible d'extraire l'APK",
    L"Déposez un APK, une sauvegarde ou un dossier data",
    L"Dossier data défini",
    L"Aucun dossier .depot trouvé",
    L"Version supprimée",
    L"Échec de la suppression",
    L"Sauvegarde importée",
    L"Échec de l'import",
    L"Import terminé",
    L"Sauvegarde exportée",
    L"Échec de l'export",
    L"Export terminé",
    L"Aucune sauvegarde auto",
    L"Sauvegarde restaurée",
    L"Échec de la restauration",
    L"Restauration terminée",
    L"Mise à jour auto activée",
    L"Mise à jour auto désactivée",
    L"Recherche de mises à jour...",
    L"Mise à jour v%s disponible",
    L"Vous êtes à jour (v%s)",
    L"Version v%s ignorée",
    L"Configurez d'abord vos fichiers Android",
    L"Vérification...",
    L"Hors ligne",
    L"v%s disponible",
    L"À jour",
    L"Sélectionnez un APK Real Racing 3",
    L"Sélectionnez le dossier com.ea.games.r3_row",
    L"Importer une sauvegarde",
    L"Exporter une sauvegarde",
    L"Supprimer la version",
    L"Supprimer « %s » ?\n\nCela supprimera :\n%s\n\nVos autres versions ne seront pas touchées. Exportez votre sauvegarde avant si besoin.",
    L"Restaurer une sauvegarde",
    L"Restaurer la sauvegarde ?\n\n%s\n\nVotre sauvegarde actuelle sera sauvegardée avant.",
    L"Nouvelle version",
    L"Crée un dossier dans versions/ pour isoler ses sauvegardes et fichiers.",
    L"ex. Project Resurrection, RR3 7.6.0, Mon Mod",
    L"Dossier : versions/%s",
    L"Saisissez un nom avec des lettres ou chiffres.",
    L"versions/%s existe déjà.",
    L"Mise à jour disponible",
    L"Mise à jour Real Racing 3 PC",
    L"Une nouvelle mise à jour est prête.\nVos sauvegardes, réglages et fichiers Android seront conservés.",
    L"Ouvrir la release sur GitHub",
    L"Ignorer version",
    L"Plus tard",
    L"Mettre à jour",
    L"Réessayer",
    L"Connexion à GitHub...",
    L"Téléchargement de ",
    L"Extraction de la mise à jour...",
    L"Redémarrage pour installer...",
    L"Installation de la mise à jour...",
    L"Annulation...",
    L"Mise à jour annulée.",
    L"Échec de la mise à jour.",

    // Theme tab
    L"Sombre",
    L"Clair",
    L"Teto",
    L"Hiver",
    L"Ce thème sera bientôt supprimé",
    L"Thème sombre",
    L"Thème clair",
    L"Thème Teto",
    L"Thème hiver",
    L"Langue",
    L"Langue : %s",

    // About tab
    L"Par paithon_xd · Portage Windows non officiel de Real Racing 3",
    L"Voir sur GitHub",
    L"Buy Me a Coffee",
    L"Crédits open source",
    L"Recompilateur CPU ARM64",
    L"Exécute OpenGL ES sur Direct3D 11",
    L"Fenêtre, audio, clavier et manette",
    L"Décompresse APK, sauvegardes et ressources",
    L"Utilitaires C++ utilisés par Dynarmic",
    L"Décodage textures ETC1 et PNG",
    L"Real Racing 3 est une marque d'Electronic Arts Inc. Aucun fichier EA inclus.",

    // Startup loading screen
    L"Préparation des fichiers du jeu",
    L"Analyse des ressources",
    L"Initialisation graphique",
    L"Chargement des bibliothèques",
    L"Initialisation du moteur",
    L"Démarrage du jeu",
    L"Chargement des shaders et ressources",
};
static_assert(std::size(kStringsFr) == kStrCount, "kStringsFr size mismatch");

struct RegisteredTable {
    UiLang lang;
    const wchar_t* const* strings;
};

constexpr RegisteredTable kTables[] = {
    {UiLang::En, kStringsEn},
    {UiLang::Fr, kStringsFr},
};

std::atomic<uint8_t> g_active_lang{static_cast<uint8_t>(UiLang::En)};

const wchar_t* const* FindTable(UiLang lang) {
    for (const auto& t : kTables) {
        if (t.lang == lang) return t.strings;
    }
    return nullptr;
}

std::string LowerAscii(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

} // namespace

UiLang ParseUiLang(const std::string& code, UiLang fallback) {
    const std::string low = LowerAscii(code);
    if (low.empty()) return fallback;
    for (const auto& info : kLangInfos) {
        if (low == LowerAscii(info.code) && FindTable(info.lang) != nullptr) {
            return info.lang;
        }
    }
    if (low == "zh_cn" || low == "zh-cn") {
        return FindTable(UiLang::ZhHans) ? UiLang::ZhHans : fallback;
    }
    if (low == "zh_tw" || low == "zh-tw" || low == "zh_hk" || low == "zh-hk") {
        return FindTable(UiLang::ZhHant) ? UiLang::ZhHant : fallback;
    }
    return fallback;
}

const char* UiLangToCode(UiLang lang) {
    return GetLangInfo(lang).code;
}

const LangInfo& GetLangInfo(UiLang lang) {
    const size_t idx = static_cast<size_t>(lang);
    if (idx < kLangInfos.size()) return kLangInfos[idx];
    return kLangInfos[0];
}

const std::vector<UiLang>& AvailableLanguages() {
    static const std::vector<UiLang> kAvail = []() {
        std::vector<UiLang> out;
        out.reserve(std::size(kTables));
        for (const auto& t : kTables) out.push_back(t.lang);
        return out;
    }();
    return kAvail;
}

void SetActiveUiLang(UiLang lang) {
    if (!FindTable(lang)) lang = UiLang::En;
    g_active_lang.store(static_cast<uint8_t>(lang), std::memory_order_release);
}

UiLang GetActiveUiLang() {
    const auto idx = g_active_lang.load(std::memory_order_acquire);
    if (idx >= static_cast<uint8_t>(UiLang::Count)) return UiLang::En;
    return static_cast<UiLang>(idx);
}

const wchar_t* Tr(StrId id) {
    const size_t idx = static_cast<size_t>(id);
    if (idx >= kStrCount) return L"";
    const wchar_t* const* tbl = FindTable(GetActiveUiLang());
    if (tbl && tbl[idx] && tbl[idx][0] != L'\0') return tbl[idx];
    return kStringsEn[idx];
}

std::string TrUtf8(StrId id) {
    const wchar_t* w = Tr(id);
    if (!w || !*w) return {};
    const int len = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
    if (len <= 1) return {};
    std::string out(static_cast<size_t>(len - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w, -1, out.data(), len, nullptr, nullptr);
    return out;
}

std::wstring TrFmt(StrId id, const wchar_t* arg1, const wchar_t* arg2) {
    const wchar_t* fmt = Tr(id);
    std::wstring out;
    bool used1 = false;
    for (const wchar_t* p = fmt; *p; ++p) {
        if (p[0] == L'%' && p[1] == L's') {
            const wchar_t* rep = !used1 ? arg1 : arg2;
            used1 = true;
            if (rep) out += rep;
            ++p;
        } else {
            out.push_back(*p);
        }
    }
    return out;
}
