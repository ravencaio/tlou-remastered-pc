"""Why the game stopped, in the player's words: diagnose() reads a run's exit code and logs, and TEXT
says what happened and what to do about it, in the launcher's languages.

Used by the launcher's two looks and by tools/run_game.py (TLOU Game.exe). No Tk here.
"""
import re
from pathlib import Path

# What the run's output says, in order: the first match wins. The same words in a line that is not a
# failure are left out on purpose ("waiting for the page file to grow" is printed by runs that go on).
PATTERNS = (
    ("memory", r"cannot commit \d+ MiB|is the page file large enough|enlarge the page file|page file is full"
               r"|std::bad_alloc|Out of memory|Cannot allocate|MemoryError|WinError 1455"),
    ("disk_full", r"No space left on device|WinError 112|not enough space on the disk"),
    ("cpu", r"this CPU lacks|This CPU lacks"),
    ("no_runtime", r"Build the runtime first"),
    ("old_exe", r"eboot\.bin is still version 1\.00's"),
    ("no_vulkan", r"No physical devices found|Failed to enumerate physical devices|ErrorIncompatibleDriver"),
    ("graphics", r"[Dd]evice lost|ErrorDeviceLost|ErrorOutOfDeviceMemory"),
    ("access", r"PermissionError|WinError 5\]"),
    ("bad_files", r"Game folder not found|is encrypted \(a retail SELF\)|SCE_KERNEL_ERROR_EIO|CalledProcessError|ValueError:"),
)
TIME_LIMIT = 124        # probe_tlou.py --seconds: a test run's own end
LOG_TAIL = 4 << 20      # a session's log can be large; what stopped it is at the end


def read_log(path):
    try:
        with open(path, "rb") as f:
            f.seek(0, 2)
            f.seek(max(0, f.tell() - LOG_TAIL))
            return f.read().decode("utf-8", "replace")
    except OSError:
        return ""


def diagnose(code, run_log, boot_log):
    """(kind, line) of a run that failed: a key of TEXT and the log's own words; None when it ended well."""
    if code in (0, TIME_LIMIT):
        return None
    text = read_log(run_log)
    if '"exit_code"' in text:      # the game itself started: before that, boot.log is an earlier run's
        boot = read_log(boot_log)
        text += "\n" + boot
        if "creating the Vulkan instance" in boot and "Vulkan instance created" not in boot:
            return "no_vulkan", ""
    for kind, pattern in PATTERNS:
        found = re.search(rf"^.*(?:{pattern}).*$", text, re.MULTILINE)
        if found:
            return kind, found[0].strip()[:300]
    found = re.search(r"^.*(?:\*\*\* ASSERTION|^STOP:|^Fault:|^Fatal:|^ERROR:).*$", text, re.MULTILINE)
    return "crash", (found[0].strip()[:300] + " " if found else "") + f"(exit code {code})"


def message(language, kind, line="", windows=True, button=True):
    """(title, text) for a dialog. `button`: it has the "Open memory settings" button the steps name."""
    texts = TEXT.get(language, TEXT["en"])
    title, text = texts[kind]
    if kind == "memory" and windows:
        steps = texts["memory_steps"].split("\n")
        intro = steps[0] if button else f"{steps[0]}\n1. {texts['memory_settings']}."
        text += "\n\n" + "\n".join([intro, *steps[1 if button else 2:]])
    if kind in ("crash", "launcher") and line:
        text += f"\n\n{texts['details']}: {line}"
    return title, text


def log_error(folder, text):
    """Keeps a launcher error's traceback in the logs folder; the file, or None."""
    import time
    path = Path(folder) / "launcher-error.log"
    try:
        path.parent.mkdir(parents=True, exist_ok=True)
        with path.open("a", encoding="utf-8") as out:
            out.write(f"{time.strftime('%Y-%m-%d %H:%M:%S')}\n{text}\n")
        return path
    except OSError:
        return None


# Per language: the failures (title, what happened and what to do) and the unpacking window's texts.
TEXT = {
    "en": {
        "memory": ("Not enough memory",
                   "Windows ran out of memory, so the game had to close. Your game files and saves are fine.\n\n"
                   "Close other programs, web browsers above all, and press Play again."),
        "memory_steps": "If it happens again, let Windows use more disk space as memory:\n"
                        "1. Select “Open memory settings” below.\n"
                        "2. Open the Advanced tab and select Change.\n"
                        "3. Tick “Automatically manage paging file size for all drives” and select OK.\n"
                        "4. Restart the PC.",
        "disk_full": ("The disk is full",
                      "There is no free space left on the drive, so the game could not start or go on.\n\n"
                      "Free at least 10 GB on the drive with this launcher and press Play again."),
        "cpu": ("This processor is not supported",
                "The game uses processor instructions this PC does not have. It needs an Intel Core of 2011 or newer, "
                "or an AMD Ryzen. It cannot run on this PC."),
        "no_runtime": ("A file of the port is missing",
                       "gow3-probe.exe, the program that runs the game, is not in the launcher's folder. An antivirus may "
                       "have removed it, or the zip was not extracted completely.\n\nExtract the whole download again to a "
                       "new folder. If the file disappears again, allow it in your antivirus."),
        "old_exe": ("The game needs update 1.11",
                    "The game folder holds version 1.00's program, and the port only runs version 1.11's.\n\n"
                    "Unpack update 1.11 in Folders, with “Unpack PKG files”, and press Play again."),
        "no_vulkan": ("The graphics card could not be used",
                      "The game needs a graphics card with Vulkan 1.3, and Windows did not offer one.\n\n"
                      "Install the newest driver from NVIDIA's, AMD's or Intel's website, restart the PC and try again. "
                      "A card that is too old for Vulkan 1.3 cannot run the game."),
        "graphics": ("The graphics card stopped responding",
                     "The graphics driver failed or its memory ran out, so the game had to close.\n\n"
                     "1. Close other games and programs that use the graphics card.\n"
                     "2. Choose a lower Resolution in Video.\n"
                     "3. Install the newest graphics driver and restart the PC."),
        "access": ("Windows refused access to a file",
                   "The launcher could not read or write a file it needs.\n\nMove the launcher's folder out of Program "
                   "Files or OneDrive, for example to C:\\Games, and check that your antivirus does not block it."),
        "bad_files": ("The game files cannot be used",
                      "The game folder is missing, incomplete, damaged or still encrypted.\n\n"
                      "In Folders, choose the folder with eboot.bin, or unpack your PKG files again with “Unpack PKG files”."),
        "crash": ("The game stopped unexpectedly",
                  "The game closed because of an error.\n\n"
                  "1. Press Play again: some errors happen only once.\n"
                  "2. Restart the PC and install the newest graphics driver.\n"
                  "3. If it still happens, select “Open log” and send that file with your report on GitHub."),
        "launcher": ("Something went wrong in the launcher",
                     "The last action could not be completed. Try it again, and restart the launcher if it fails again."),
        "running": ("The game is already running", "Close it before starting it again."),
        "details": "Details", "memory_settings": "Open memory settings", "memory_question": "Open the memory settings now?",
        "no_game": "Game not found in {}. Open Folders to choose it or to unpack your PKG files.",
        "no_exe": "gow3-probe.exe is missing. Extract the whole download again, and check your antivirus.",
        "no_updates": "Ready. Updates could not be checked: no internet connection, or GitHub did not answer.",
        "no_log": "There is no log yet. It is made when the game starts:\n{}",
        "no_open": "The file could not be opened. You can find it here:\n{}",
        "unpack": "Unpack PKG files", "unpack_tip": "Unpacks your own PKG files of the game, its update and its DLCs, and chooses the folder.",
        "unpack_note": "Choose the folder with your decrypted PKG files of the game. The update and the DLCs are found in it too.",
        "unpack_from": "Folder with the PKG files", "unpack_to": "Where to put the unpacked game",
        "unpack_english": "Keep only the English voices (saves disk space)", "unpack_start": "Unpack", "unpack_stop": "Stop",
        "unpack_looking": "Looking at the PKG files…", "unpack_found": "Found: {} game, {} update, {} DLC.",
        "unpack_none": "No PKG files of the game or its update are in this folder. Choose another one.",
        "unpack_busy": "Unpacking… {}%. This takes several minutes.", "unpack_stopping": "Stopping…",
        "unpack_stopped": "Stopped. The unfinished files were deleted.",
        "unpack_done": "Done. The game folder is chosen: you can press Play.",
        "unpack_failed": "The files could not be unpacked. Check that the PKG files are complete and decrypted, and that the drive has enough space.",
        "unpack_confirm_stop": "Stop unpacking? The unfinished files will be deleted.",
    },
    "pt": {
        "memory": ("Memória insuficiente",
                   "O Windows ficou sem memória, e o jogo precisou fechar. Os arquivos do jogo e os saves estão intactos.\n\n"
                   "Feche outros programas, principalmente navegadores, e clique em Jogar de novo."),
        "memory_steps": "Se acontecer de novo, deixe o Windows usar mais espaço em disco como memória:\n"
                        "1. Clique em “Abrir configurações de memória” abaixo.\n"
                        "2. Abra a aba Avançado e clique em Alterar.\n"
                        "3. Marque “Gerenciar automaticamente o tamanho do arquivo de paginação de todas as unidades” e clique em OK.\n"
                        "4. Reinicie o PC.",
        "disk_full": ("O disco está cheio",
                      "Não há espaço livre na unidade, e o jogo não pôde iniciar ou continuar.\n\n"
                      "Libere pelo menos 10 GB na unidade deste launcher e clique em Jogar de novo."),
        "cpu": ("Este processador não é compatível",
                "O jogo usa instruções que o processador deste PC não tem. É preciso um Intel Core de 2011 ou mais novo, ou "
                "um AMD Ryzen. O jogo não roda neste PC."),
        "no_runtime": ("Falta um arquivo do port",
                       "gow3-probe.exe, o programa que roda o jogo, não está na pasta do launcher. Um antivírus pode ter "
                       "removido o arquivo, ou o zip não foi extraído por completo.\n\nExtraia o download inteiro de novo em "
                       "uma pasta nova. Se o arquivo sumir outra vez, permita-o no antivírus."),
        "old_exe": ("O jogo precisa da atualização 1.11",
                    "A pasta do jogo tem o programa da versão 1.00, e o port só roda o da 1.11.\n\n"
                    "Extraia a atualização 1.11 em Pastas, com “Extrair arquivos PKG”, e clique em Jogar de novo."),
        "no_vulkan": ("Não foi possível usar a placa de vídeo",
                      "O jogo precisa de uma placa de vídeo com Vulkan 1.3, e o Windows não ofereceu nenhuma.\n\n"
                      "Instale o driver mais novo do site da NVIDIA, AMD ou Intel, reinicie o PC e tente de novo. Uma placa "
                      "antiga demais para o Vulkan 1.3 não roda o jogo."),
        "graphics": ("A placa de vídeo parou de responder",
                     "O driver de vídeo falhou ou a memória dele acabou, e o jogo precisou fechar.\n\n"
                     "1. Feche outros jogos e programas que usam a placa de vídeo.\n"
                     "2. Escolha uma Resolução menor em Vídeo.\n"
                     "3. Instale o driver de vídeo mais novo e reinicie o PC."),
        "access": ("O Windows negou o acesso a um arquivo",
                   "O launcher não conseguiu ler ou gravar um arquivo necessário.\n\nTire a pasta do launcher de Arquivos de "
                   "Programas ou do OneDrive, por exemplo para C:\\Jogos, e confira se o antivírus não a bloqueia."),
        "bad_files": ("Os arquivos do jogo não podem ser usados",
                      "A pasta do jogo não existe, está incompleta, danificada ou ainda criptografada.\n\n"
                      "Em Pastas, escolha a pasta com eboot.bin, ou extraia seus PKG de novo com “Extrair arquivos PKG”."),
        "crash": ("O jogo parou inesperadamente",
                  "O jogo fechou por causa de um erro.\n\n"
                  "1. Clique em Jogar de novo: alguns erros acontecem só uma vez.\n"
                  "2. Reinicie o PC e instale o driver de vídeo mais novo.\n"
                  "3. Se continuar, clique em “Abrir log” e envie esse arquivo com seu relato no GitHub."),
        "launcher": ("Algo deu errado no launcher",
                     "A última ação não pôde ser concluída. Tente de novo e, se falhar outra vez, reinicie o launcher."),
        "running": ("O jogo já está aberto", "Feche-o antes de iniciar de novo."),
        "details": "Detalhes", "memory_settings": "Abrir configurações de memória", "memory_question": "Abrir as configurações de memória agora?",
        "no_game": "Jogo não encontrado em {}. Abra Pastas para escolher a pasta ou extrair seus arquivos PKG.",
        "no_exe": "Falta o gow3-probe.exe. Extraia o download inteiro de novo e confira o antivírus.",
        "no_updates": "Pronto. Não foi possível procurar atualizações: sem internet, ou o GitHub não respondeu.",
        "no_log": "Ainda não há log. Ele é criado quando o jogo inicia:\n{}",
        "no_open": "Não foi possível abrir o arquivo. Ele está aqui:\n{}",
        "unpack": "Extrair arquivos PKG", "unpack_tip": "Extrai seus próprios PKG do jogo, da atualização e das DLCs, e escolhe a pasta.",
        "unpack_note": "Escolha a pasta com seus arquivos PKG descriptografados do jogo. A atualização e as DLCs também são achadas nela.",
        "unpack_from": "Pasta com os arquivos PKG", "unpack_to": "Onde colocar o jogo extraído",
        "unpack_english": "Manter só as vozes em inglês (economiza espaço)", "unpack_start": "Extrair", "unpack_stop": "Parar",
        "unpack_looking": "Examinando os arquivos PKG…", "unpack_found": "Encontrados: {} jogo, {} atualização, {} DLC.",
        "unpack_none": "Não há PKG do jogo nem da atualização nesta pasta. Escolha outra.",
        "unpack_busy": "Extraindo… {}%. Isso leva vários minutos.", "unpack_stopping": "Parando…",
        "unpack_stopped": "Parado. Os arquivos incompletos foram apagados.",
        "unpack_done": "Concluído. A pasta do jogo foi escolhida: já pode clicar em Jogar.",
        "unpack_failed": "Não foi possível extrair os arquivos. Confira se os PKG estão completos e descriptografados e se há espaço na unidade.",
        "unpack_confirm_stop": "Parar a extração? Os arquivos incompletos serão apagados.",
    },
    "es": {
        "memory": ("Memoria insuficiente",
                   "Windows se quedó sin memoria y el juego tuvo que cerrarse. Los archivos del juego y las partidas están bien.\n\n"
                   "Cierra otros programas, sobre todo los navegadores, y pulsa Jugar de nuevo."),
        "memory_steps": "Si vuelve a ocurrir, deja que Windows use más espacio de disco como memoria:\n"
                        "1. Pulsa “Abrir ajustes de memoria” abajo.\n"
                        "2. Abre la pestaña Opciones avanzadas y pulsa Cambiar.\n"
                        "3. Marca “Administrar automáticamente el tamaño del archivo de paginación para todas las unidades” y pulsa Aceptar.\n"
                        "4. Reinicia el PC.",
        "disk_full": ("El disco está lleno",
                      "No queda espacio libre en la unidad, y el juego no pudo iniciarse o continuar.\n\n"
                      "Libera al menos 10 GB en la unidad de este launcher y pulsa Jugar de nuevo."),
        "cpu": ("Este procesador no es compatible",
                "El juego usa instrucciones que el procesador de este PC no tiene. Necesita un Intel Core de 2011 o posterior, "
                "o un AMD Ryzen. No puede funcionar en este PC."),
        "no_runtime": ("Falta un archivo del port",
                       "gow3-probe.exe, el programa que ejecuta el juego, no está en la carpeta del launcher. Puede que un "
                       "antivirus lo haya eliminado o que el zip no se extrajera por completo.\n\nExtrae de nuevo toda la "
                       "descarga en una carpeta nueva. Si el archivo vuelve a desaparecer, permítelo en el antivirus."),
        "old_exe": ("El juego necesita la actualización 1.11",
                    "La carpeta del juego contiene el programa de la versión 1.00, y el port solo ejecuta el de la 1.11.\n\n"
                    "Extrae la actualización 1.11 en Carpetas, con “Extraer archivos PKG”, y pulsa Jugar de nuevo."),
        "no_vulkan": ("No se pudo usar la tarjeta gráfica",
                      "El juego necesita una tarjeta gráfica con Vulkan 1.3, y Windows no ofreció ninguna.\n\n"
                      "Instala el controlador más reciente desde la web de NVIDIA, AMD o Intel, reinicia el PC e inténtalo de "
                      "nuevo. Una tarjeta demasiado antigua para Vulkan 1.3 no puede ejecutar el juego."),
        "graphics": ("La tarjeta gráfica dejó de responder",
                     "El controlador gráfico falló o se quedó sin memoria, y el juego tuvo que cerrarse.\n\n"
                     "1. Cierra otros juegos y programas que usen la tarjeta gráfica.\n"
                     "2. Elige una Resolución menor en Vídeo.\n"
                     "3. Instala el controlador gráfico más reciente y reinicia el PC."),
        "access": ("Windows denegó el acceso a un archivo",
                   "El launcher no pudo leer o escribir un archivo que necesita.\n\nSaca la carpeta del launcher de Archivos de "
                   "programa o de OneDrive, por ejemplo a C:\\Juegos, y comprueba que el antivirus no la bloquee."),
        "bad_files": ("No se pueden usar los archivos del juego",
                      "La carpeta del juego no existe, está incompleta, dañada o todavía cifrada.\n\n"
                      "En Carpetas, elige la carpeta con eboot.bin o extrae otra vez tus PKG con “Extraer archivos PKG”."),
        "crash": ("El juego se detuvo inesperadamente",
                  "El juego se cerró por un error.\n\n"
                  "1. Pulsa Jugar de nuevo: algunos errores ocurren una sola vez.\n"
                  "2. Reinicia el PC e instala el controlador gráfico más reciente.\n"
                  "3. Si sigue ocurriendo, pulsa “Abrir registro” y envía ese archivo con tu informe en GitHub."),
        "launcher": ("Algo falló en el launcher",
                     "No se pudo completar la última acción. Inténtalo de nuevo y, si vuelve a fallar, reinicia el launcher."),
        "running": ("El juego ya está abierto", "Ciérralo antes de iniciarlo de nuevo."),
        "details": "Detalles", "memory_settings": "Abrir ajustes de memoria", "memory_question": "¿Abrir ahora los ajustes de memoria?",
        "no_game": "Juego no encontrado en {}. Abre Carpetas para elegirlo o para extraer tus archivos PKG.",
        "no_exe": "Falta gow3-probe.exe. Extrae de nuevo toda la descarga y revisa el antivirus.",
        "no_updates": "Listo. No se pudieron buscar actualizaciones: sin conexión a internet o GitHub no respondió.",
        "no_log": "Todavía no hay registro. Se crea al iniciar el juego:\n{}",
        "no_open": "No se pudo abrir el archivo. Está aquí:\n{}",
        "unpack": "Extraer archivos PKG", "unpack_tip": "Extrae tus propios PKG del juego, la actualización y los DLC, y elige la carpeta.",
        "unpack_note": "Elige la carpeta con tus archivos PKG descifrados del juego. También se buscan en ella la actualización y los DLC.",
        "unpack_from": "Carpeta con los archivos PKG", "unpack_to": "Dónde poner el juego extraído",
        "unpack_english": "Conservar solo las voces en inglés (ahorra espacio)", "unpack_start": "Extraer", "unpack_stop": "Detener",
        "unpack_looking": "Examinando los archivos PKG…", "unpack_found": "Encontrados: {} juego, {} actualización, {} DLC.",
        "unpack_none": "No hay PKG del juego ni de su actualización en esta carpeta. Elige otra.",
        "unpack_busy": "Extrayendo… {} %. Tarda varios minutos.", "unpack_stopping": "Deteniendo…",
        "unpack_stopped": "Detenido. Se borraron los archivos incompletos.",
        "unpack_done": "Listo. La carpeta del juego está elegida: ya puedes pulsar Jugar.",
        "unpack_failed": "No se pudieron extraer los archivos. Comprueba que los PKG estén completos y descifrados y que haya espacio en la unidad.",
        "unpack_confirm_stop": "¿Detener la extracción? Se borrarán los archivos incompletos.",
    },
    "fr": {
        "memory": ("Mémoire insuffisante",
                   "Windows n'avait plus de mémoire et le jeu a dû se fermer. Les fichiers du jeu et les sauvegardes sont intacts.\n\n"
                   "Fermez les autres programmes, surtout les navigateurs, puis appuyez de nouveau sur Jouer."),
        "memory_steps": "Si cela se reproduit, laissez Windows utiliser plus d'espace disque comme mémoire :\n"
                        "1. Cliquez sur « Ouvrir les réglages de mémoire » ci-dessous.\n"
                        "2. Ouvrez l'onglet Avancé et cliquez sur Modifier.\n"
                        "3. Cochez « Gestion automatique du fichier d'échange pour tous les lecteurs » et cliquez sur OK.\n"
                        "4. Redémarrez le PC.",
        "disk_full": ("Le disque est plein",
                      "Il n'y a plus d'espace libre sur le lecteur, et le jeu n'a pas pu démarrer ou continuer.\n\n"
                      "Libérez au moins 10 Go sur le lecteur de ce launcher, puis appuyez de nouveau sur Jouer."),
        "cpu": ("Ce processeur n'est pas compatible",
                "Le jeu utilise des instructions que le processeur de ce PC n'a pas. Il faut un Intel Core de 2011 ou plus récent, "
                "ou un AMD Ryzen. Le jeu ne peut pas fonctionner sur ce PC."),
        "no_runtime": ("Un fichier du port est manquant",
                       "gow3-probe.exe, le programme qui exécute le jeu, n'est pas dans le dossier du launcher. Un antivirus l'a "
                       "peut-être supprimé, ou le zip n'a pas été extrait en entier.\n\nExtrayez de nouveau tout le téléchargement "
                       "dans un nouveau dossier. Si le fichier disparaît encore, autorisez-le dans l'antivirus."),
        "old_exe": ("Le jeu a besoin de la mise à jour 1.11",
                    "Le dossier du jeu contient le programme de la version 1.00, et le port n'exécute que celui de la 1.11.\n\n"
                    "Extrayez la mise à jour 1.11 dans Dossiers, avec « Extraire des fichiers PKG », puis appuyez de nouveau sur Jouer."),
        "no_vulkan": ("La carte graphique n'a pas pu être utilisée",
                      "Le jeu a besoin d'une carte graphique avec Vulkan 1.3, et Windows n'en a proposé aucune.\n\n"
                      "Installez le dernier pilote depuis le site de NVIDIA, d'AMD ou d'Intel, redémarrez le PC et réessayez. Une "
                      "carte trop ancienne pour Vulkan 1.3 ne peut pas exécuter le jeu."),
        "graphics": ("La carte graphique ne répond plus",
                     "Le pilote graphique a échoué ou n'avait plus de mémoire, et le jeu a dû se fermer.\n\n"
                     "1. Fermez les autres jeux et programmes qui utilisent la carte graphique.\n"
                     "2. Choisissez une Résolution plus basse dans Vidéo.\n"
                     "3. Installez le dernier pilote graphique et redémarrez le PC."),
        "access": ("Windows a refusé l'accès à un fichier",
                   "Le launcher n'a pas pu lire ou écrire un fichier nécessaire.\n\nDéplacez le dossier du launcher hors de "
                   "Programmes ou de OneDrive, par exemple vers C:\\Jeux, et vérifiez que l'antivirus ne le bloque pas."),
        "bad_files": ("Les fichiers du jeu sont inutilisables",
                      "Le dossier du jeu est absent, incomplet, endommagé ou encore chiffré.\n\n"
                      "Dans Dossiers, choisissez le dossier contenant eboot.bin, ou extrayez de nouveau vos PKG avec « Extraire des fichiers PKG »."),
        "crash": ("Le jeu s'est arrêté de façon inattendue",
                  "Le jeu s'est fermé à cause d'une erreur.\n\n"
                  "1. Appuyez de nouveau sur Jouer : certaines erreurs n'arrivent qu'une fois.\n"
                  "2. Redémarrez le PC et installez le dernier pilote graphique.\n"
                  "3. Si cela continue, cliquez sur « Ouvrir le journal » et joignez ce fichier à votre signalement sur GitHub."),
        "launcher": ("Un problème est survenu dans le launcher",
                     "La dernière action n'a pas pu être terminée. Réessayez, et redémarrez le launcher si elle échoue encore."),
        "running": ("Le jeu est déjà ouvert", "Fermez-le avant de le relancer."),
        "details": "Détails", "memory_settings": "Ouvrir les réglages de mémoire", "memory_question": "Ouvrir les réglages de mémoire maintenant ?",
        "no_game": "Jeu introuvable dans {}. Ouvrez Dossiers pour le choisir ou pour extraire vos fichiers PKG.",
        "no_exe": "gow3-probe.exe est manquant. Extrayez de nouveau tout le téléchargement et vérifiez l'antivirus.",
        "no_updates": "Prêt. Impossible de chercher les mises à jour : pas de connexion internet, ou GitHub n'a pas répondu.",
        "no_log": "Il n'y a pas encore de journal. Il est créé au démarrage du jeu :\n{}",
        "no_open": "Le fichier n'a pas pu être ouvert. Il se trouve ici :\n{}",
        "unpack": "Extraire des fichiers PKG", "unpack_tip": "Extrait vos propres PKG du jeu, de la mise à jour et des DLC, et choisit le dossier.",
        "unpack_note": "Choisissez le dossier contenant vos fichiers PKG déchiffrés du jeu. La mise à jour et les DLC y sont aussi cherchés.",
        "unpack_from": "Dossier des fichiers PKG", "unpack_to": "Où placer le jeu extrait",
        "unpack_english": "Garder seulement les voix anglaises (économise de l'espace)", "unpack_start": "Extraire", "unpack_stop": "Arrêter",
        "unpack_looking": "Examen des fichiers PKG…", "unpack_found": "Trouvé : {} jeu, {} mise à jour, {} DLC.",
        "unpack_none": "Aucun PKG du jeu ou de sa mise à jour dans ce dossier. Choisissez-en un autre.",
        "unpack_busy": "Extraction… {} %. Cela prend plusieurs minutes.", "unpack_stopping": "Arrêt…",
        "unpack_stopped": "Arrêté. Les fichiers incomplets ont été supprimés.",
        "unpack_done": "Terminé. Le dossier du jeu est choisi : vous pouvez appuyer sur Jouer.",
        "unpack_failed": "Les fichiers n'ont pas pu être extraits. Vérifiez que les PKG sont complets et déchiffrés et que le lecteur a assez d'espace.",
        "unpack_confirm_stop": "Arrêter l'extraction ? Les fichiers incomplets seront supprimés.",
    },
    "de": {
        "memory": ("Nicht genug Speicher",
                   "Windows hatte keinen Arbeitsspeicher mehr, daher musste das Spiel beendet werden. Spieldateien und Spielstände sind in Ordnung.\n\n"
                   "Schließe andere Programme, vor allem Browser, und klicke erneut auf Spielen."),
        "memory_steps": "Falls es wieder passiert, lass Windows mehr Festplattenplatz als Speicher nutzen:\n"
                        "1. Klicke unten auf „Speichereinstellungen öffnen“.\n"
                        "2. Öffne den Reiter Erweitert und klicke auf Ändern.\n"
                        "3. Aktiviere „Auslagerungsdateigröße für alle Laufwerke automatisch verwalten“ und klicke auf OK.\n"
                        "4. Starte den PC neu.",
        "disk_full": ("Das Laufwerk ist voll",
                      "Auf dem Laufwerk ist kein Platz mehr, daher konnte das Spiel nicht starten oder weiterlaufen.\n\n"
                      "Gib mindestens 10 GB auf dem Laufwerk dieses Launchers frei und klicke erneut auf Spielen."),
        "cpu": ("Dieser Prozessor wird nicht unterstützt",
                "Das Spiel nutzt Befehle, die der Prozessor dieses PCs nicht hat. Nötig ist ein Intel Core ab 2011 oder ein "
                "AMD Ryzen. Auf diesem PC kann es nicht laufen."),
        "no_runtime": ("Eine Datei des Ports fehlt",
                       "gow3-probe.exe, das Programm, das das Spiel ausführt, fehlt im Ordner des Launchers. Vielleicht hat ein "
                       "Virenscanner sie entfernt, oder die Zip wurde nicht ganz entpackt.\n\nEntpacke den ganzen Download erneut "
                       "in einen neuen Ordner. Verschwindet die Datei wieder, erlaube sie im Virenscanner."),
        "old_exe": ("Das Spiel braucht Update 1.11",
                    "Der Spielordner enthält das Programm von Version 1.00, und der Port startet nur das von 1.11.\n\n"
                    "Entpacke Update 1.11 unter Ordner mit „PKG-Dateien entpacken“ und klicke erneut auf Spielen."),
        "no_vulkan": ("Die Grafikkarte konnte nicht genutzt werden",
                      "Das Spiel braucht eine Grafikkarte mit Vulkan 1.3, und Windows hat keine angeboten.\n\n"
                      "Installiere den neuesten Treiber von der Website von NVIDIA, AMD oder Intel, starte den PC neu und versuche "
                      "es noch einmal. Eine Karte, die für Vulkan 1.3 zu alt ist, kann das Spiel nicht ausführen."),
        "graphics": ("Die Grafikkarte reagiert nicht mehr",
                     "Der Grafiktreiber ist ausgefallen oder hatte keinen Speicher mehr, daher musste das Spiel beendet werden.\n\n"
                     "1. Schließe andere Spiele und Programme, die die Grafikkarte nutzen.\n"
                     "2. Wähle unter Video eine niedrigere Auflösung.\n"
                     "3. Installiere den neuesten Grafiktreiber und starte den PC neu."),
        "access": ("Windows hat den Zugriff auf eine Datei verweigert",
                   "Der Launcher konnte eine benötigte Datei nicht lesen oder schreiben.\n\nVerschiebe den Ordner des Launchers aus "
                   "Programme oder OneDrive heraus, zum Beispiel nach C:\\Spiele, und prüfe, ob der Virenscanner ihn blockiert."),
        "bad_files": ("Die Spieldateien sind nicht verwendbar",
                      "Der Spielordner fehlt, ist unvollständig, beschädigt oder noch verschlüsselt.\n\n"
                      "Wähle unter Ordner den Ordner mit eboot.bin, oder entpacke deine PKG-Dateien erneut mit „PKG-Dateien entpacken“."),
        "crash": ("Das Spiel wurde unerwartet beendet",
                  "Das Spiel wurde wegen eines Fehlers geschlossen.\n\n"
                  "1. Klicke erneut auf Spielen: Manche Fehler treten nur einmal auf.\n"
                  "2. Starte den PC neu und installiere den neuesten Grafiktreiber.\n"
                  "3. Passiert es weiterhin, klicke auf „Log öffnen“ und schicke diese Datei mit deinem Bericht auf GitHub."),
        "launcher": ("Im Launcher ist etwas schiefgegangen",
                     "Die letzte Aktion konnte nicht abgeschlossen werden. Versuche es erneut und starte den Launcher neu, falls es wieder scheitert."),
        "running": ("Das Spiel läuft bereits", "Schließe es, bevor du es erneut startest."),
        "details": "Details", "memory_settings": "Speichereinstellungen öffnen", "memory_question": "Speichereinstellungen jetzt öffnen?",
        "no_game": "Spiel nicht gefunden in {}. Öffne Ordner, um es zu wählen oder deine PKG-Dateien zu entpacken.",
        "no_exe": "gow3-probe.exe fehlt. Entpacke den ganzen Download erneut und prüfe den Virenscanner.",
        "no_updates": "Bereit. Updates konnten nicht gesucht werden: keine Internetverbindung, oder GitHub hat nicht geantwortet.",
        "no_log": "Es gibt noch kein Log. Es entsteht beim Start des Spiels:\n{}",
        "no_open": "Die Datei konnte nicht geöffnet werden. Sie liegt hier:\n{}",
        "unpack": "PKG-Dateien entpacken", "unpack_tip": "Entpackt deine eigenen PKG-Dateien des Spiels, des Updates und der DLCs und wählt den Ordner.",
        "unpack_note": "Wähle den Ordner mit deinen entschlüsselten PKG-Dateien des Spiels. Update und DLCs werden dort ebenfalls gesucht.",
        "unpack_from": "Ordner mit den PKG-Dateien", "unpack_to": "Ziel für das entpackte Spiel",
        "unpack_english": "Nur die englischen Stimmen behalten (spart Platz)", "unpack_start": "Entpacken", "unpack_stop": "Stoppen",
        "unpack_looking": "PKG-Dateien werden geprüft…", "unpack_found": "Gefunden: {} Spiel, {} Update, {} DLC.",
        "unpack_none": "In diesem Ordner sind keine PKG-Dateien des Spiels oder seines Updates. Wähle einen anderen.",
        "unpack_busy": "Wird entpackt… {} %. Das dauert einige Minuten.", "unpack_stopping": "Wird gestoppt…",
        "unpack_stopped": "Gestoppt. Die unfertigen Dateien wurden gelöscht.",
        "unpack_done": "Fertig. Der Spielordner ist gewählt: Du kannst auf Spielen klicken.",
        "unpack_failed": "Die Dateien konnten nicht entpackt werden. Prüfe, ob die PKG-Dateien vollständig und entschlüsselt sind und genug Platz frei ist.",
        "unpack_confirm_stop": "Entpacken stoppen? Die unfertigen Dateien werden gelöscht.",
    },
    "it": {
        "memory": ("Memoria insufficiente",
                   "Windows ha esaurito la memoria e il gioco si è dovuto chiudere. I file del gioco e i salvataggi sono intatti.\n\n"
                   "Chiudi gli altri programmi, soprattutto i browser, e premi di nuovo Gioca."),
        "memory_steps": "Se succede ancora, lascia che Windows usi più spazio su disco come memoria:\n"
                        "1. Premi “Apri impostazioni di memoria” qui sotto.\n"
                        "2. Apri la scheda Avanzate e premi Cambia.\n"
                        "3. Spunta “Gestisci automaticamente dimensioni file di paging per tutte le unità” e premi OK.\n"
                        "4. Riavvia il PC.",
        "disk_full": ("Il disco è pieno",
                      "Non c'è più spazio libero sull'unità e il gioco non ha potuto avviarsi o continuare.\n\n"
                      "Libera almeno 10 GB sull'unità di questo launcher e premi di nuovo Gioca."),
        "cpu": ("Questo processore non è supportato",
                "Il gioco usa istruzioni che il processore di questo PC non ha. Serve un Intel Core del 2011 o più recente, oppure "
                "un AMD Ryzen. Non può funzionare su questo PC."),
        "no_runtime": ("Manca un file del port",
                       "gow3-probe.exe, il programma che esegue il gioco, non è nella cartella del launcher. Forse un antivirus "
                       "l'ha rimosso, oppure lo zip non è stato estratto del tutto.\n\nEstrai di nuovo tutto il download in una "
                       "cartella nuova. Se il file sparisce ancora, consentilo nell'antivirus."),
        "old_exe": ("Il gioco richiede l'aggiornamento 1.11",
                    "La cartella del gioco contiene il programma della versione 1.00, e il port avvia solo quello della 1.11.\n\n"
                    "Estrai l'aggiornamento 1.11 in Cartelle, con “Estrai file PKG”, e premi di nuovo Gioca."),
        "no_vulkan": ("Impossibile usare la scheda grafica",
                      "Il gioco richiede una scheda grafica con Vulkan 1.3 e Windows non ne ha offerta nessuna.\n\n"
                      "Installa il driver più recente dal sito di NVIDIA, AMD o Intel, riavvia il PC e riprova. Una scheda troppo "
                      "vecchia per Vulkan 1.3 non può eseguire il gioco."),
        "graphics": ("La scheda grafica non risponde più",
                     "Il driver grafico si è bloccato o ha esaurito la memoria, e il gioco si è dovuto chiudere.\n\n"
                     "1. Chiudi gli altri giochi e programmi che usano la scheda grafica.\n"
                     "2. Scegli una Risoluzione più bassa in Video.\n"
                     "3. Installa il driver grafico più recente e riavvia il PC."),
        "access": ("Windows ha negato l'accesso a un file",
                   "Il launcher non ha potuto leggere o scrivere un file necessario.\n\nSposta la cartella del launcher fuori da "
                   "Programmi o OneDrive, per esempio in C:\\Giochi, e controlla che l'antivirus non la blocchi."),
        "bad_files": ("I file del gioco non sono utilizzabili",
                      "La cartella del gioco manca, è incompleta, danneggiata o ancora cifrata.\n\n"
                      "In Cartelle, scegli la cartella con eboot.bin oppure estrai di nuovo i tuoi PKG con “Estrai file PKG”."),
        "crash": ("Il gioco si è interrotto in modo imprevisto",
                  "Il gioco si è chiuso a causa di un errore.\n\n"
                  "1. Premi di nuovo Gioca: alcuni errori capitano una volta sola.\n"
                  "2. Riavvia il PC e installa il driver grafico più recente.\n"
                  "3. Se succede ancora, premi “Apri log” e invia quel file con la tua segnalazione su GitHub."),
        "launcher": ("Qualcosa è andato storto nel launcher",
                     "L'ultima azione non è stata completata. Riprova e, se fallisce ancora, riavvia il launcher."),
        "running": ("Il gioco è già aperto", "Chiudilo prima di avviarlo di nuovo."),
        "details": "Dettagli", "memory_settings": "Apri impostazioni di memoria", "memory_question": "Aprire ora le impostazioni di memoria?",
        "no_game": "Gioco non trovato in {}. Apri Cartelle per sceglierlo o per estrarre i tuoi file PKG.",
        "no_exe": "Manca gow3-probe.exe. Estrai di nuovo tutto il download e controlla l'antivirus.",
        "no_updates": "Pronto. Impossibile cercare aggiornamenti: nessuna connessione a internet, o GitHub non ha risposto.",
        "no_log": "Non c'è ancora un log. Viene creato all'avvio del gioco:\n{}",
        "no_open": "Impossibile aprire il file. Si trova qui:\n{}",
        "unpack": "Estrai file PKG", "unpack_tip": "Estrae i tuoi PKG del gioco, dell'aggiornamento e dei DLC, e sceglie la cartella.",
        "unpack_note": "Scegli la cartella con i tuoi file PKG decifrati del gioco. Anche l'aggiornamento e i DLC vengono cercati lì.",
        "unpack_from": "Cartella con i file PKG", "unpack_to": "Dove mettere il gioco estratto",
        "unpack_english": "Tieni solo le voci in inglese (risparmia spazio)", "unpack_start": "Estrai", "unpack_stop": "Ferma",
        "unpack_looking": "Esame dei file PKG…", "unpack_found": "Trovati: {} gioco, {} aggiornamento, {} DLC.",
        "unpack_none": "In questa cartella non ci sono PKG del gioco o del suo aggiornamento. Scegline un'altra.",
        "unpack_busy": "Estrazione… {}%. Richiede diversi minuti.", "unpack_stopping": "Arresto…",
        "unpack_stopped": "Fermato. I file incompleti sono stati eliminati.",
        "unpack_done": "Fatto. La cartella del gioco è scelta: puoi premere Gioca.",
        "unpack_failed": "Impossibile estrarre i file. Controlla che i PKG siano completi e decifrati e che ci sia spazio sull'unità.",
        "unpack_confirm_stop": "Fermare l'estrazione? I file incompleti verranno eliminati.",
    },
    "pl": {
        "memory": ("Za mało pamięci",
                   "Windowsowi zabrakło pamięci i gra musiała się zamknąć. Pliki gry i zapisy są nienaruszone.\n\n"
                   "Zamknij inne programy, zwłaszcza przeglądarki, i ponownie naciśnij Graj."),
        "memory_steps": "Jeśli to się powtórzy, pozwól Windowsowi używać więcej miejsca na dysku jako pamięci:\n"
                        "1. Naciśnij „Otwórz ustawienia pamięci” poniżej.\n"
                        "2. Otwórz kartę Zaawansowane i naciśnij Zmień.\n"
                        "3. Zaznacz „Automatycznie zarządzaj rozmiarem pliku stronicowania dla wszystkich dysków” i naciśnij OK.\n"
                        "4. Uruchom ponownie komputer.",
        "disk_full": ("Dysk jest pełny",
                      "Na dysku nie ma wolnego miejsca, więc gra nie mogła się uruchomić lub działać dalej.\n\n"
                      "Zwolnij co najmniej 10 GB na dysku z tym launcherem i ponownie naciśnij Graj."),
        "cpu": ("Ten procesor nie jest obsługiwany",
                "Gra używa instrukcji, których procesor tego komputera nie ma. Potrzebny jest Intel Core z 2011 roku lub nowszy "
                "albo AMD Ryzen. Gra nie zadziała na tym komputerze."),
        "no_runtime": ("Brakuje pliku portu",
                       "W folderze launchera nie ma gow3-probe.exe, programu uruchamiającego grę. Mógł go usunąć antywirus albo "
                       "plik zip nie został w całości rozpakowany.\n\nRozpakuj ponownie całą pobraną paczkę do nowego folderu. "
                       "Jeśli plik znów zniknie, zezwól na niego w antywirusie."),
        "old_exe": ("Gra wymaga aktualizacji 1.11",
                    "Folder gry zawiera program w wersji 1.00, a port uruchamia tylko wersję 1.11.\n\n"
                    "Rozpakuj aktualizację 1.11 w Folderach przyciskiem „Rozpakuj pliki PKG” i ponownie naciśnij Graj."),
        "no_vulkan": ("Nie można użyć karty graficznej",
                      "Gra wymaga karty graficznej z Vulkan 1.3, a Windows żadnej nie udostępnił.\n\n"
                      "Zainstaluj najnowszy sterownik ze strony NVIDIA, AMD lub Intel, uruchom ponownie komputer i spróbuj jeszcze "
                      "raz. Karta zbyt stara dla Vulkan 1.3 nie uruchomi gry."),
        "graphics": ("Karta graficzna przestała odpowiadać",
                     "Sterownik graficzny zawiódł lub zabrakło mu pamięci i gra musiała się zamknąć.\n\n"
                     "1. Zamknij inne gry i programy używające karty graficznej.\n"
                     "2. Wybierz niższą Rozdzielczość w zakładce Obraz.\n"
                     "3. Zainstaluj najnowszy sterownik graficzny i uruchom ponownie komputer."),
        "access": ("Windows odmówił dostępu do pliku",
                   "Launcher nie mógł odczytać lub zapisać potrzebnego pliku.\n\nPrzenieś folder launchera poza Program Files lub "
                   "OneDrive, na przykład do C:\\Gry, i sprawdź, czy antywirus go nie blokuje."),
        "bad_files": ("Nie można użyć plików gry",
                      "Folderu gry brakuje albo jest niekompletny, uszkodzony lub nadal zaszyfrowany.\n\n"
                      "W Folderach wybierz folder z eboot.bin albo ponownie rozpakuj pliki PKG przyciskiem „Rozpakuj pliki PKG”."),
        "crash": ("Gra niespodziewanie się zatrzymała",
                  "Gra zamknęła się z powodu błędu.\n\n"
                  "1. Ponownie naciśnij Graj: niektóre błędy zdarzają się tylko raz.\n"
                  "2. Uruchom ponownie komputer i zainstaluj najnowszy sterownik graficzny.\n"
                  "3. Jeśli to się powtarza, naciśnij „Otwórz log” i wyślij ten plik ze zgłoszeniem na GitHubie."),
        "launcher": ("Coś poszło nie tak w launcherze",
                     "Nie udało się dokończyć ostatniej czynności. Spróbuj ponownie, a jeśli znów się nie uda, uruchom launcher jeszcze raz."),
        "running": ("Gra jest już uruchomiona", "Zamknij ją przed ponownym uruchomieniem."),
        "details": "Szczegóły", "memory_settings": "Otwórz ustawienia pamięci", "memory_question": "Otworzyć teraz ustawienia pamięci?",
        "no_game": "Nie znaleziono gry w {}. Otwórz Foldery, aby ją wybrać lub rozpakować pliki PKG.",
        "no_exe": "Brakuje gow3-probe.exe. Rozpakuj ponownie całą pobraną paczkę i sprawdź antywirusa.",
        "no_updates": "Gotowe. Nie udało się sprawdzić aktualizacji: brak internetu lub GitHub nie odpowiedział.",
        "no_log": "Nie ma jeszcze logu. Powstaje przy uruchomieniu gry:\n{}",
        "no_open": "Nie udało się otworzyć pliku. Znajduje się tutaj:\n{}",
        "unpack": "Rozpakuj pliki PKG", "unpack_tip": "Rozpakowuje twoje pliki PKG gry, aktualizacji i DLC oraz wybiera folder.",
        "unpack_note": "Wybierz folder z odszyfrowanymi plikami PKG gry. Aktualizacja i DLC też są w nim wyszukiwane.",
        "unpack_from": "Folder z plikami PKG", "unpack_to": "Gdzie umieścić rozpakowaną grę",
        "unpack_english": "Zachowaj tylko angielskie głosy (oszczędza miejsce)", "unpack_start": "Rozpakuj", "unpack_stop": "Zatrzymaj",
        "unpack_looking": "Sprawdzanie plików PKG…", "unpack_found": "Znaleziono: gra {}, aktualizacja {}, DLC {}.",
        "unpack_none": "W tym folderze nie ma plików PKG gry ani jej aktualizacji. Wybierz inny.",
        "unpack_busy": "Rozpakowywanie… {}%. To potrwa kilka minut.", "unpack_stopping": "Zatrzymywanie…",
        "unpack_stopped": "Zatrzymano. Niedokończone pliki zostały usunięte.",
        "unpack_done": "Gotowe. Folder gry jest wybrany: możesz nacisnąć Graj.",
        "unpack_failed": "Nie udało się rozpakować plików. Sprawdź, czy pliki PKG są kompletne i odszyfrowane oraz czy na dysku jest dość miejsca.",
        "unpack_confirm_stop": "Zatrzymać rozpakowywanie? Niedokończone pliki zostaną usunięte.",
    },
    "ru": {
        "memory": ("Недостаточно памяти",
                   "В Windows закончилась память, и игра закрылась. Файлы игры и сохранения не пострадали.\n\n"
                   "Закройте другие программы, прежде всего браузеры, и снова нажмите «Играть»."),
        "memory_steps": "Если это повторится, разрешите Windows использовать больше места на диске как память:\n"
                        "1. Нажмите «Открыть настройки памяти» ниже.\n"
                        "2. Откройте вкладку «Дополнительно» и нажмите «Изменить».\n"
                        "3. Отметьте «Автоматически выбирать объём файла подкачки» и нажмите «ОК».\n"
                        "4. Перезагрузите компьютер.",
        "disk_full": ("Диск заполнен",
                      "На диске не осталось места, и игра не смогла запуститься или продолжить работу.\n\n"
                      "Освободите не менее 10 ГБ на диске с этим лаунчером и снова нажмите «Играть»."),
        "cpu": ("Этот процессор не поддерживается",
                "Игра использует инструкции, которых нет у процессора этого компьютера. Нужен Intel Core 2011 года или новее "
                "либо AMD Ryzen. На этом компьютере игра не запустится."),
        "no_runtime": ("Не хватает файла порта",
                       "В папке лаунчера нет gow3-probe.exe, программы, которая запускает игру. Возможно, её удалил антивирус или "
                       "архив распакован не полностью.\n\nРаспакуйте весь архив заново в новую папку. Если файл снова исчезнет, "
                       "разрешите его в антивирусе."),
        "old_exe": ("Игре нужно обновление 1.11",
                    "В папке игры лежит программа версии 1.00, а порт запускает только версию 1.11.\n\n"
                    "Распакуйте обновление 1.11 в разделе «Папки» кнопкой «Распаковать файлы PKG» и снова нажмите «Играть»."),
        "no_vulkan": ("Не удалось использовать видеокарту",
                      "Игре нужна видеокарта с Vulkan 1.3, но Windows её не предоставила.\n\n"
                      "Установите новейший драйвер с сайта NVIDIA, AMD или Intel, перезагрузите компьютер и попробуйте снова. "
                      "Видеокарта, слишком старая для Vulkan 1.3, игру не запустит."),
        "graphics": ("Видеокарта перестала отвечать",
                     "Произошёл сбой драйвера видеокарты или закончилась её память, и игра закрылась.\n\n"
                     "1. Закройте другие игры и программы, которые используют видеокарту.\n"
                     "2. Выберите меньшее разрешение в разделе «Видео».\n"
                     "3. Установите новейший драйвер видеокарты и перезагрузите компьютер."),
        "access": ("Windows запретила доступ к файлу",
                   "Лаунчер не смог прочитать или записать нужный файл.\n\nПереместите папку лаунчера из Program Files или OneDrive, "
                   "например в C:\\Games, и проверьте, не блокирует ли её антивирус."),
        "bad_files": ("Файлы игры нельзя использовать",
                      "Папка игры отсутствует, неполная, повреждена или всё ещё зашифрована.\n\n"
                      "В разделе «Папки» выберите папку с eboot.bin или заново распакуйте файлы PKG кнопкой «Распаковать файлы PKG»."),
        "crash": ("Игра неожиданно остановилась",
                  "Игра закрылась из-за ошибки.\n\n"
                  "1. Снова нажмите «Играть»: некоторые ошибки случаются один раз.\n"
                  "2. Перезагрузите компьютер и установите новейший драйвер видеокарты.\n"
                  "3. Если ошибка повторяется, откройте журнал кнопкой ниже и приложите этот файл к сообщению на GitHub."),
        "launcher": ("В лаунчере что-то пошло не так",
                     "Последнее действие не удалось выполнить. Попробуйте ещё раз, а при повторной ошибке перезапустите лаунчер."),
        "running": ("Игра уже запущена", "Закройте её перед повторным запуском."),
        "details": "Подробности", "memory_settings": "Открыть настройки памяти", "memory_question": "Открыть настройки памяти сейчас?",
        "no_game": "Игра не найдена в {}. Откройте «Папки», чтобы выбрать её или распаковать файлы PKG.",
        "no_exe": "Не хватает gow3-probe.exe. Распакуйте весь архив заново и проверьте антивирус.",
        "no_updates": "Готово. Не удалось проверить обновления: нет интернета или GitHub не ответил.",
        "no_log": "Журнала пока нет. Он создаётся при запуске игры:\n{}",
        "no_open": "Не удалось открыть файл. Он находится здесь:\n{}",
        "unpack": "Распаковать файлы PKG", "unpack_tip": "Распаковывает ваши файлы PKG игры, обновления и DLC и выбирает папку.",
        "unpack_note": "Выберите папку с вашими расшифрованными файлами PKG игры. Обновление и DLC тоже ищутся в ней.",
        "unpack_from": "Папка с файлами PKG", "unpack_to": "Куда поместить распакованную игру",
        "unpack_english": "Оставить только английскую озвучку (экономит место)", "unpack_start": "Распаковать", "unpack_stop": "Остановить",
        "unpack_looking": "Проверка файлов PKG…", "unpack_found": "Найдено: игра {}, обновление {}, DLC {}.",
        "unpack_none": "В этой папке нет файлов PKG игры или её обновления. Выберите другую.",
        "unpack_busy": "Распаковка… {}%. Это займёт несколько минут.", "unpack_stopping": "Остановка…",
        "unpack_stopped": "Остановлено. Незаконченные файлы удалены.",
        "unpack_done": "Готово. Папка игры выбрана: можно нажать «Играть».",
        "unpack_failed": "Не удалось распаковать файлы. Проверьте, что файлы PKG полные и расшифрованы и что на диске достаточно места.",
        "unpack_confirm_stop": "Остановить распаковку? Незаконченные файлы будут удалены.",
    },
    "ja": {
        "memory": ("メモリが不足しています",
                   "Windows のメモリが足りなくなり、ゲームが終了しました。ゲームファイルとセーブは無事です。\n\n"
                   "ブラウザーなど他のプログラムを閉じてから、もう一度プレイを押してください。"),
        "memory_steps": "再び起きる場合は、Windows がディスクをメモリとして多く使えるようにします。\n"
                        "1. 下の「メモリ設定を開く」を選びます。\n"
                        "2. 「詳細設定」タブを開き、「変更」を選びます。\n"
                        "3. 「すべてのドライブのページング ファイルのサイズを自動的に管理する」にチェックを入れて OK を選びます。\n"
                        "4. PC を再起動します。",
        "disk_full": ("ディスクがいっぱいです",
                      "ドライブに空き容量がないため、ゲームを開始または続行できませんでした。\n\n"
                      "このランチャーがあるドライブに 10 GB 以上の空きを作り、もう一度プレイを押してください。"),
        "cpu": ("このプロセッサには対応していません",
                "ゲームが使う命令を、この PC のプロセッサは備えていません。2011 年以降の Intel Core か AMD Ryzen が必要です。この PC では動作しません。"),
        "no_runtime": ("移植版のファイルがありません",
                       "ゲームを動かす gow3-probe.exe がランチャーのフォルダーにありません。ウイルス対策ソフトが削除したか、zip が完全に展開されていない可能性があります。\n\n"
                       "ダウンロードしたファイル全体を新しいフォルダーに展開し直してください。再び消える場合は、ウイルス対策ソフトで許可してください。"),
        "old_exe": ("アップデート 1.11 が必要です",
                    "ゲームフォルダーにはバージョン 1.00 のプログラムが入っていますが、移植版は 1.11 のものでしか動きません。\n\n"
                    "フォルダーの「PKG ファイルを展開」でアップデート 1.11 を展開し、もう一度プレイを押してください。"),
        "no_vulkan": ("グラフィックスカードを使用できません",
                      "ゲームには Vulkan 1.3 対応のグラフィックスカードが必要ですが、Windows で見つかりませんでした。\n\n"
                      "NVIDIA、AMD、Intel のサイトから最新のドライバーを入れ、PC を再起動してもう一度お試しください。Vulkan 1.3 に対応しない古いカードでは動作しません。"),
        "graphics": ("グラフィックスカードが応答しなくなりました",
                     "グラフィックスドライバーに障害が起きたか、そのメモリが足りなくなり、ゲームが終了しました。\n\n"
                     "1. グラフィックスカードを使う他のゲームやプログラムを閉じます。\n"
                     "2. 映像で解像度を下げます。\n"
                     "3. 最新のグラフィックスドライバーを入れて PC を再起動します。"),
        "access": ("Windows がファイルへのアクセスを拒否しました",
                   "ランチャーが必要なファイルを読み書きできませんでした。\n\nランチャーのフォルダーを Program Files や OneDrive の外、たとえば C:\\Games に移し、"
                   "ウイルス対策ソフトがブロックしていないか確認してください。"),
        "bad_files": ("ゲームファイルを使用できません",
                      "ゲームフォルダーがないか、不完全、破損、または暗号化されたままです。\n\n"
                      "フォルダーで eboot.bin のあるフォルダーを選ぶか、「PKG ファイルを展開」で PKG を展開し直してください。"),
        "crash": ("ゲームが予期せず停止しました",
                  "エラーのためゲームが終了しました。\n\n"
                  "1. もう一度プレイを押してください。一度しか起きないエラーもあります。\n"
                  "2. PC を再起動し、最新のグラフィックスドライバーを入れます。\n"
                  "3. それでも起きる場合は、下のボタンでログを開き、そのファイルを GitHub の報告に添付してください。"),
        "launcher": ("ランチャーで問題が発生しました",
                     "最後の操作を完了できませんでした。もう一度試し、再び失敗する場合はランチャーを再起動してください。"),
        "running": ("ゲームはすでに起動しています", "もう一度起動する前に閉じてください。"),
        "details": "詳細", "memory_settings": "メモリ設定を開く", "memory_question": "今すぐメモリ設定を開きますか?",
        "no_game": "{} にゲームが見つかりません。フォルダーを開いて選ぶか、PKG ファイルを展開してください。",
        "no_exe": "gow3-probe.exe がありません。ダウンロード全体を展開し直し、ウイルス対策ソフトを確認してください。",
        "no_updates": "準備完了。アップデートを確認できませんでした。インターネット接続がないか、GitHub が応答しません。",
        "no_log": "ログはまだありません。ゲームの起動時に作られます:\n{}",
        "no_open": "ファイルを開けませんでした。場所はこちらです:\n{}",
        "unpack": "PKG ファイルを展開", "unpack_tip": "お持ちのゲーム、アップデート、DLC の PKG を展開し、フォルダーを選択します。",
        "unpack_note": "復号済みのゲームの PKG ファイルがあるフォルダーを選んでください。アップデートと DLC もその中から探します。",
        "unpack_from": "PKG ファイルのフォルダー", "unpack_to": "展開したゲームの保存先",
        "unpack_english": "英語音声だけを残す (容量を節約)", "unpack_start": "展開", "unpack_stop": "停止",
        "unpack_looking": "PKG ファイルを確認中…", "unpack_found": "見つかったもの: ゲーム {}、アップデート {}、DLC {}。",
        "unpack_none": "このフォルダーにはゲームやアップデートの PKG がありません。別のフォルダーを選んでください。",
        "unpack_busy": "展開中… {}%。数分かかります。", "unpack_stopping": "停止中…",
        "unpack_stopped": "停止しました。途中のファイルは削除されました。",
        "unpack_done": "完了しました。ゲームフォルダーが選択されたので、プレイを押せます。",
        "unpack_failed": "ファイルを展開できませんでした。PKG が完全で復号済みか、ドライブに十分な空きがあるか確認してください。",
        "unpack_confirm_stop": "展開を停止しますか? 途中のファイルは削除されます。",
    },
}
