/* The starters' error messages (tlou-launcher.c, tlou-game.c) in the launcher's languages. The
 * language is the one picked in the launcher (ui_language in analysis\tlou-user\launcher.json),
 * else Windows' display language, else English, as the launcher's own default. */
#ifndef TLOU_MESSAGES_H
#define TLOU_MESSAGES_H

#include <windows.h>
#include "tlou-starter-crt.h"

enum { MSG_NO_LAUNCHER_SCRIPT, MSG_LAUNCHER_FAILED, MSG_NO_GAME_SCRIPT, MSG_GAME_FAILED, MSG_COUNT };

/* Same order as the launcher's UI_LANGUAGES. */
static const char *const LANGUAGE_CODES[] = {"pt", "en", "es", "fr", "de", "it", "pl", "ru", "ja"};
#define LANGUAGE_COUNT (sizeof(LANGUAGE_CODES) / sizeof(LANGUAGE_CODES[0]))
#define ENGLISH 1

static const wchar_t *const MESSAGES[LANGUAGE_COUNT][MSG_COUNT] = {
    {   /* pt */
        L"tlou_launcher.pyw não foi encontrado ao lado deste arquivo.",
        L"O launcher não abriu. Extraia o download inteiro de novo em uma pasta nova e veja se o "
        L"antivírus não removeu arquivos. Se você usa o código-fonte, instale o Python e adicione-o ao "
        L"PATH.",
        L"tools\\run_game.py não foi encontrado ao lado deste arquivo.",
        L"O jogo não abriu. Extraia o download inteiro de novo em uma pasta nova e veja se o antivírus "
        L"não removeu arquivos. Se você usa o código-fonte, instale o Python e adicione-o ao PATH."
        L"\n\nLog: analysis\\tlou\\launcher-run.log",
    },
    {   /* en */
        L"tlou_launcher.pyw was not found beside this file.",
        L"The launcher did not open. Extract the whole download again to a new folder and check that "
        L"your antivirus did not remove files. If you use the source code, install Python and add it to "
        L"the PATH.",
        L"tools\\run_game.py was not found beside this file.",
        L"The game did not open. Extract the whole download again to a new folder and check that your "
        L"antivirus did not remove files. If you use the source code, install Python and add it to the "
        L"PATH."
        L"\n\nLog: analysis\\tlou\\launcher-run.log",
    },
    {   /* es */
        L"No se encontró tlou_launcher.pyw junto a este archivo.",
        L"El launcher no se abrió. Extrae de nuevo toda la descarga en una carpeta nueva y comprueba que "
        L"el antivirus no haya eliminado archivos. Si usas el código fuente, instala Python y añádelo al "
        L"PATH.",
        L"No se encontró tools\\run_game.py junto a este archivo.",
        L"El juego no se abrió. Extrae de nuevo toda la descarga en una carpeta nueva y comprueba que el "
        L"antivirus no haya eliminado archivos. Si usas el código fuente, instala Python y añádelo al "
        L"PATH."
        L"\n\nLog: analysis\\tlou\\launcher-run.log",
    },
    {   /* fr */
        L"tlou_launcher.pyw est introuvable à côté de ce fichier.",
        L"Le launcher ne s'est pas ouvert. Extrayez de nouveau tout le téléchargement dans un nouveau "
        L"dossier et vérifiez que l'antivirus n'a pas supprimé de fichiers. Si vous utilisez le code "
        L"source, installez Python et ajoutez-le au PATH.",
        L"tools\\run_game.py est introuvable à côté de ce fichier.",
        L"Le jeu ne s'est pas ouvert. Extrayez de nouveau tout le téléchargement dans un nouveau dossier "
        L"et vérifiez que l'antivirus n'a pas supprimé de fichiers. Si vous utilisez le code source, "
        L"installez Python et ajoutez-le au PATH."
        L"\n\nLog: analysis\\tlou\\launcher-run.log",
    },
    {   /* de */
        L"tlou_launcher.pyw wurde neben dieser Datei nicht gefunden.",
        L"Der Launcher wurde nicht geöffnet. Entpacke den ganzen Download noch einmal in einen neuen "
        L"Ordner und prüfe, ob der Virenscanner Dateien entfernt hat. Wenn du den Quellcode nutzt, "
        L"installiere Python und füge es zum PATH hinzu.",
        L"tools\\run_game.py wurde neben dieser Datei nicht gefunden.",
        L"Das Spiel wurde nicht gestartet. Entpacke den ganzen Download noch einmal in einen neuen "
        L"Ordner und prüfe, ob der Virenscanner Dateien entfernt hat. Wenn du den Quellcode nutzt, "
        L"installiere Python und füge es zum PATH hinzu."
        L"\n\nLog: analysis\\tlou\\launcher-run.log",
    },
    {   /* it */
        L"tlou_launcher.pyw non è stato trovato accanto a questo file.",
        L"Il launcher non si è aperto. Estrai di nuovo tutto il download in una cartella nuova e "
        L"controlla che l'antivirus non abbia rimosso dei file. Se usi il codice sorgente, installa "
        L"Python e aggiungilo al PATH.",
        L"tools\\run_game.py non è stato trovato accanto a questo file.",
        L"Il gioco non si è aperto. Estrai di nuovo tutto il download in una cartella nuova e controlla "
        L"che l'antivirus non abbia rimosso dei file. Se usi il codice sorgente, installa Python e "
        L"aggiungilo al PATH."
        L"\n\nLog: analysis\\tlou\\launcher-run.log",
    },
    {   /* pl */
        L"Nie znaleziono tlou_launcher.pyw obok tego pliku.",
        L"Launcher się nie otworzył. Wypakuj ponownie całe pobrane archiwum do nowego folderu i sprawdź, "
        L"czy antywirus nie usunął plików. Jeśli używasz kodu źródłowego, zainstaluj Pythona i dodaj go "
        L"do zmiennej PATH.",
        L"Nie znaleziono tools\\run_game.py obok tego pliku.",
        L"Gra się nie uruchomiła. Wypakuj ponownie całe pobrane archiwum do nowego folderu i sprawdź, "
        L"czy antywirus nie usunął plików. Jeśli używasz kodu źródłowego, zainstaluj Pythona i dodaj go "
        L"do zmiennej PATH."
        L"\n\nLog: analysis\\tlou\\launcher-run.log",
    },
    {   /* ru */
        L"Файл tlou_launcher.pyw не найден "
        L"рядом с этим файлом.",
        L"Лаунчер не открылся. Распакуйте весь архив заново в новую папку и проверьте, не удалил ли "
        L"антивирус файлы. Если вы используете исходный код, установите Python и добавьте его в PATH.",
        L"Файл tools\\run_game.py не найден "
        L"рядом с этим файлом.",
        L"Игра не запустилась. Распакуйте весь архив заново в новую папку и проверьте, не удалил ли "
        L"антивирус файлы. Если вы используете исходный код, установите Python и добавьте его в PATH."
        L"\n\nLog: analysis\\tlou\\launcher-run.log",
    },
    {   /* ja */
        L"このファイルの隣に tlou_launcher.pyw "
        L"が見つかりません。",
        L"ランチャーを開けませんでした。ダウンロードしたファイル全体を新しいフォルダーにもう一度展開し、ウイル"
        L"ス対策ソフトがファイルを削除していないか確認してください。ソースコードを使う場合は、Python を"
        L"インストールして PATH に追加してください。",
        L"このファイルの隣に tools\\run_game.py "
        L"が見つかりません。",
        L"ゲームを開始できませんでした。ダウンロードしたファイル全体を新しいフォルダーにもう一度展開し、ウイル"
        L"ス対策ソフトがファイルを削除していないか確認してください。ソースコードを使う場合は、Python を"
        L"インストールして PATH に追加してください。"
        L"\n\nLog: analysis\\tlou\\launcher-run.log",
    },
};

/* ui_language from <root>\analysis\tlou-user\launcher.json; -1 when missing or unknown. */
static int saved_language(const wchar_t *root)
{
    static wchar_t path[32768];
    static char text[65536];
    format(path, 32768, L"%ls\\analysis\\tlou-user\\launcher.json", root);
    HANDLE file = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING,
                              FILE_ATTRIBUTE_NORMAL, NULL);
    if (file == INVALID_HANDLE_VALUE)
        return -1;
    DWORD read = 0;
    BOOL ok = ReadFile(file, text, sizeof(text) - 1, &read, NULL);
    CloseHandle(file);
    if (!ok)
        return -1;
    text[read] = 0;
    const char *key = find_text(text, "\"ui_language\"");
    if (!key)
        return -1;
    const char *value = find_char(key + 13, '"');
    if (!value)
        return -1;
    value++;
    for (size_t i = 0; i < LANGUAGE_COUNT; i++)
        if (same_start(value, LANGUAGE_CODES[i], 2) && value[2] == '"')
            return (int)i;
    return -1;
}

static int windows_language(void)
{
    switch (PRIMARYLANGID(GetUserDefaultUILanguage())) {
    case LANG_PORTUGUESE: return 0;
    case LANG_SPANISH: return 2;
    case LANG_FRENCH: return 3;
    case LANG_GERMAN: return 4;
    case LANG_ITALIAN: return 5;
    case LANG_POLISH: return 6;
    case LANG_RUSSIAN: return 7;
    case LANG_JAPANESE: return 8;
    default: return ENGLISH;
    }
}

/* dir: the starter's folder. The settings are under it (release package, TLOU Game.exe in the
 * repository) or under its parent (TLOU Launcher.exe in the repository's launcher\). */
static const wchar_t *message(const wchar_t *dir, int id)
{
    static wchar_t parent[32768];
    int language = saved_language(dir);
    if (language < 0) {
        format(parent, 32768, L"%ls\\..", dir);
        language = saved_language(parent);
    }
    if (language < 0)
        language = windows_language();
    return MESSAGES[language][id];
}

#endif
