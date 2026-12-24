"""The Last of Us Remastered: game launcher (Tkinter, nothing to install).

Reads and writes the settings the game reads (tlou.ini in the player data's tlou-user folder,
analysis/tlou-user in a checkout, GOW3_DATA_DIR or ~/.local/share/tlou-remastered in the AppImage;
other keys stay as they are), keeps its own switches in launcher.json beside it and starts
tools/probe_tlou.py.
Usage: tlou_launcher.pyw [--seconds N] [--close-after S]   (for tests: a time limit for the game, and
for the launcher's window; default none)
"""
import ctypes
import json
import math
import os
from pathlib import Path
import random
import struct
import subprocess
import sys
import threading
import time
import tkinter as tk
from tkinter import filedialog, messagebox, ttk

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import updater  # noqa: E402  (launcher/updater.py: updates from the GitHub releases)
ROOT = HERE.parent
sys.path.insert(0, str(ROOT / "tools"))
import gow3_data  # noqa: E402  (tools/gow3_data.py: the player data's root folder, GOW3_DATA_DIR)
# The player data (settings, saves, logs, caches) lives outside the package's own folder:
# analysis/ in a checkout, or GOW3_DATA_DIR (~/.local/share/tlou-remastered inside the AppImage,
# whose filesystem is read-only).
DATA = gow3_data.data_root(ROOT)
ICON = HERE / "assets/icon.ico"   # made from the player's own picture, not in the repository
GAME_ICON = "sce_sys/icon0.png"   # without it, the icon of the player's own dump, read at run time
USER = DATA / "tlou-user"
INI = USER / "tlou.ini"
SWITCHES = USER / "launcher.json"
LOG = DATA / "tlou" / "boot.log"
RUN_LOG = DATA / "tlou" / "launcher-run.log"
GAME_RUN_LOG = DATA / "tlou" / "game-run.log"
GAME = ROOT.parent / "CUSA00552"

FPS = ["30", "40", "45", "50", "55", "60", "75", "90", "100", "120"]
DISPLAY = {"borderless": "borderless", "fullscreen": "fullscreen", "windowed": "windowed"}   # text key: value
UPSCALERS = {"off": "off", "FSR 3": "fsr3", "TAA": "taa", "DLSS": "dlss", "XeSS": "xess"}
PRESETS = {"q_native": "0", "q_quality": "1", "q_balanced": "2", "q_performance": "3", "q_ultra": "4"}
# The size the game draws at (output_res in tlou.ini; tools/probe_tlou.py patches the game's
# render size to it at start). The ultrawide sizes (21:9, 32:9) also get the aspect ratio patches.
# Sizes above 4K's pixel count (5120x2160) do not fit the game's GPU memory (render_extra_mib).
RESOLUTIONS = ["640x360", "854x480", "960x540", "1024x576", "1152x648", "1280x720", "1366x768", "1600x900",
               "1920x1080", "2560x1440", "2880x1620", "3200x1800", "3840x2160",
               "1024x640", "1152x720", "1280x800", "1440x900", "1680x1050", "1920x1200", "2560x1600",
               "2560x1080", "3440x1440", "3840x1600",
               "3840x1080", "5120x1440"]
ASPECT_NAMES = [("16:9", 16 / 9, 0.01), ("16:10", 1.6, 0.01), ("21:9", 2.37, 0.035), ("32:9", 32 / 9, 0.01),
                ("4:3", 4 / 3, 0.01), ("5:4", 1.25, 0.01)]


def resolution_label(size):
    """"1920x1080 (16:9)": the name monitors are sold with (2560x1080, 3440x1440, 3840x1600: 21:9)."""
    try:
        width, height = (int(part) for part in size.lower().split("x"))
    except ValueError:
        return size
    for name, ratio, tolerance in ASPECT_NAMES:
        if abs(width / height / ratio - 1) < tolerance:
            return f"{width}x{height} ({name})"
    gcd = math.gcd(width, height)
    return f"{width}x{height} ({width // gcd}:{height // gcd})"
DEFAULT_SWITCHES = {"motion_blur": False, "job_sleep": True, "profile": False, "background_shaders": True,
                    "pro_shadows": False, "ambient_half": True, "quarter_depth": True, "low_vram": "auto",
                    "volumetric_rays": False, "shader_prep": False}
# Video memory (GOW3_LOW_VRAM, gpu/shadps4/video_core/renderer_vulkan/vk_low_vram.h): auto turns the
# low video memory mode on for cards of 3 GB or less; 2-3 GB forces it, 4 GB or more turns it off.
LOW_VRAM = {"vram_auto": "auto", "vram_low": "on", "vram_normal": "off"}
DEFAULT_LANGUAGE = "en"
# What Start-TLOU-Profile.cmd sets, for the "profiler" switch.
PROFILE_ENV = {"GOW3_PROFILE": "10", "GOW3_THREAD_IDS": "1", "GOW3_COMPUTE_WAIT_STATS": "1",
               "GOW3_FAULT_STATS": "1", "GOW3_FAULT_TIMES": "1",
               "GOW3_PROFILE_GUEST": "main,NdJobWorkerThread",
               "GOW3_SHARE_CHECK": "1", "GOW3_PROFILE_STALLS": "1",
               # Checkpoints only: the device fault report itself caused device loss at the TLOU menu.
               "GOW3_GPU_CHECKPOINTS": "4",
               # Keep buffer ranges for the dispatches immediately around the water/pallet loss.
               "GOW3_TRACE_DISPATCH": "82c46b8b,e44070db,106beafd,15d34dcb,951b339e",
               "GOW3_DUMP_DIR": str(DATA / "tlou" / "profile-user")}

# Debug menu. Live: optimizations the game re-reads every 250 ms (gow3_toggles.h, a bit set in the
# file switches one off). The file lasts one run: probe_tlou.py deletes it at the start.
TOGGLE_FILE = USER / "disabled-optimizations.txt"
TOGGLES = [
    ("Memória", [
        ("Cache de regiões de memória", 1), ("Saída rápida do rastreio de páginas", 4),
        ("Limite de consulta de operações pendentes", 8), ("Leitura rastreada por página", 2048),
        ("Páginas quentes", 32768), ("Janela em torno da falha de escrita", 65536),
        ("Escritas de memória na gravação de draws", 1 << 42), ("Escritas do jogo em ordem", 1 << 49),
    ]),
    ("Threads e gravação", [
        ("Pipeline de draws em dois estágios", 1 << 37), ("Dispatches na thread de draws", 1 << 40),
        ("Draws indiretos na thread de draws", 1 << 46), ("Tarefas na thread de draws", 1 << 38),
        ("Gravação Vulkan em thread própria", 16), ("Preparação de draws em workers", 8192),
        ("Recursos preparados nos workers", 4096), ("Entradas de draw adiantadas", 1 << 35),
        ("Ajudante de texturas (causou bugs gráficos)", 1 << 34), ("Prefetch de gravação", 1 << 32),
    ]),
    ("Cópias e sincronização", [
        ("Uploads na thread de gravação", 256), ("Cópias curtas na thread de gravação", 16384),
        ("Cópias grandes em threads paralelas", 131072), ("Cópias curtas em lote", 524288),
        ("Fences assíncronas", 262144), ("Esperas de fence adiadas", 1 << 39), ("Fences na thread Vulkan", 1 << 41),
        ("Upload sem trava", 64), ("Anel de constantes", 1 << 36), ("Shader de cópia múltipla", 1 << 43),
    ]),
    ("Texturas e estado", [
        ("Cache de fetch shaders", 2), ("Cache de descritores de textura", 32), ("Cache de busca de imagens", 128),
        ("Memo de barreiras", 512), ("Memo de bind de texturas", 1024), ("Memo de views de textura", 1 << 33),
        ("Memo de estado de render", 1 << 44), ("Memo de conjuntos de textura", 1 << 45),
        ("Caminho rápido de UpdateImage", 1 << 30),
    ]),
]

# Startup: environment of the next run; only what differs from probe_tlou.py's defaults is passed.
# (label, variable, value on, value off, on by default)
STARTUP = [
    ("Threads", [
        ("Pipeline de draws", "GOW3_DRAW_PIPE", "1", "0", True),
        ("Gravação Vulkan em thread própria", "GOW3_VK_RECORD_THREAD", "1", "0", True),
        ("Prioridade alta nas threads da GPU", "GOW3_GPU_THREAD_PRIORITY", "above", "normal", True),
        ("Fixar threads da GPU em núcleos", "GOW3_GPU_THREAD_CORES", "auto", "0", True),
        ("Prioridades das threads do jogo", "GOW3_GUEST_PRIORITY", "1", "0", True),
        ("Quadros em andamento", "GOW3_FRAMES_IN_FLIGHT", "1", "0", True),
        ("Menos esperas entre estágios", "GOW3_FEWER_DRAINS", "1", "0", True),
        ("Busca de dados sem bloquear", "GOW3_FETCH_NO_BLOCK", "1", "0", True),
        ("Timer de 1 ms", "GOW3_TIMER_RES", "1", "0", True),
        ("Sem limitação de energia", "GOW3_POWER_THROTTLE", "0", "1", True),
        ("Condition variables rápidas", "GOW3_FUTEX_COND", "1", "0", True),
        ("Reaproveitar buffers de draws", "GOW3_PREP_POOL", "1", "0", True),
        ("Economias por draw", "GOW3_CPU_TRIMS", "1", "0", True),
        ("Ajudante de texturas (causou bugs gráficos)", "GOW3_TEXTURE_HELPER", "1", "0", False),
    ]),
    ("Memória e leitura da GPU", [
        ("Escritas ao lado de dados da GPU sem espera", "GOW3_SHARE_UNFINISHED_WRITES", "1", "0", True),
        ("Resultados de DMA no fim do pipe", "GOW3_DMA_EOP_READBACK", "1", "0", True),
        ("Cópia de imagens minúsculas (foco da mira)", "GOW3_TINY_IMAGE_READBACK", "1", "0", True),
        # GitHub #57/#63: NPCs jumping or bobbing (vk_rasterizer.cpp TlouMemCpyEopReadback), and
        # the cloth joint results of every cloth size (TlouClothResults).
        ("Leitura das cópias da GPU (NPCs pulando)", "GOW3_TLOU_MEMCPY_READBACK", "1", "0", True),
        ("Juntas do tecido em todos os tamanhos", "GOW3_CLOTH_ALL_SIZES", "1", "0", True),
        ("Acesso direto à memória", "GOW3_DIRECT_MEMORY_ACCESS", "1", "0", True),
        ("TSC nativo", "GOW3_NATIVE_TSC", "1", "0", True),
        ("Buffer grande de staging reservado", "GOW3_STAGING_LARGE_MB", "128", "0", True),
    ]),
    ("Shaders e proteção", [
        ("Cache de pipelines", "GOW3_PIPELINE_CACHE", "1", "0", True),
        ("Binários de pipeline", "GOW3_PIPELINE_BINARIES", "1", "0", True),
        ("Prefetch de pipelines", "GOW3_PREFETCH_PIPELINES", "1", "0", True),
        ("Proteção da red zone", "GOW3_RED_ZONE_REWRITE", "1", "0", True),
        ("Correção da chuva branca", "GOW3_RAIN_SCALE", "0.12", "1", True),
        # On (auto): on NVIDIA cards before Turing the largest cloth solver runs as 256 threads
        # with 2 vertices each (lane_coarsening.cpp); off: as it is, which loses the device there.
        ("Contorno do tecido na GTX 900/10 (evita crash)", "GOW3_PASCAL_CLOTH512", "auto", "1", True),
    ]),
    ("Tela", [
        # GitHub #139: on a Resolution wider than 16:9, the interface's full-screen layers (menus'
        # dimming, fades, damage vignette, the rifle scope's black frame) reach the screen's edges
        # (gow3_pc/src/runtime_hud.c); off: they stop at the 16:9 edges as before.
        ("Camadas do HUD até as bordas (ultrawide)", "GOW3_HUD_BARS", "1", "0", True),
    ]),
    # The hooks on the game's own menu (gow3_pc/src/menu_exit_hook.h, menu_pc_hook.h): off, the
    # menus are the game's as they were. The first takes the other two along.
    ("Menu do jogo", [
        ("Hooks do menu do jogo (botão Sair, Configurações de PC, lista de saves)", "GOW3_MENU_EXIT", "1", "0", True),
        ("Página Configurações de PC", "GOW3_PC_MENU", "1", "0", True),
        ("Lista de saves no menu do jogo", "GOW3_NATIVE_SAVE_LIST", "1", "0", True),
    ]),
    # 15-19 Nov 2026 optimizations, each switchable for A/B tests (off: the code as before).
    ("Otimizações recentes", [
        ("Page watchers sob demanda (512 MiB a menos de RAM)", "GOW3_LAZY_PAGE_WATCHERS", "1", "0", True),
        ("Lock rápido da tabela de memória", "GOW3_FAST_REGION_LOCK", "1", "0", True),
        ("Busca rápida de locks, semáforos e threads", "GOW3_REGISTRY_FRONT", "1", "0", True),
        ("Busca direta de fences adiados", "GOW3_FENCE_LOOKUP", "1", "0", True),
        ("Busca de imagens só na primeira página", "GOW3_IMAGE_FIRST_PAGE", "1", "0", True),
        ("Staging das cópias do tamanho da cópia", "GOW3_COPY_STAGING_SIZED", "1", "0", True),
        ("Ritmo de quadros estável após engasgos", "GOW3_FLIP_REBASE", "1", "0", True),
        ("Aquecer só os 1.000 shaders mais recentes (menos RAM)", "GOW3_WARMUP_LIMIT", "1000", "0", True),
        ("Duas threads no aquecimento de shaders (NVIDIA)", "GOW3_WARMUP_THREADS", "2", "0", True),
        ("Workers de jobs ociosos esperam 1 ms (não 10)", "TLOU_JOB_SLEEP_MS", "1", "10", True),
        ("Envios à GPU pela thread de gravação Vulkan", "GOW3_ASYNC_SUBMIT", "1", "0", True),
        # 26 Nov 2026: the game's loads go forward per loading-screen frame (gpu/shim/gow3_loading.h);
        # off: the loading screen keeps the frame limit (60 FPS: a load of 91 s instead of ~27).
        ("Telas de loading sem limite de FPS (carrega mais rápido)", "GOW3_LOADING_UNCAP", "1", "0", True),
        # PR #242: during a loading screen the game's package login runs all its pending
        # callbacks per call, not one per frame (tools/probe_tlou.py package_login_batch_patch).
        ("Login de pacotes em lote no loading (carrega mais rápido)", "TLOU_FAST_LOADING", "1", "0", True),
        # 5 Dec 2026: what is recorded goes to the GPU when it has run out of work (vk_rasterizer.cpp
        # MaybeSubmitEarly, =idle); off on AMD whatever this says.
        ("Enviar o quadro à GPU quando ela fica sem trabalho (exceto AMD)", "GOW3_EARLY_SUBMIT", "idle", "0", True),
    ]),
]

# The debug menu in the launcher's languages: {Portuguese text: the other languages, in this order}.
DEBUG_LANGUAGES = ("en", "es", "fr", "de", "it", "pl", "ru", "ja")
DEBUG_TEXT = {
    'Memória': (
        'Memory',
        'Memoria',
        'Mémoire',
        'Speicher',
        'Memoria',
        'Pamięć',
        'Память',
        'メモリ'),
    'Threads e gravação': (
        'Threads and recording',
        'Hilos y grabación',
        'Threads et enregistrement',
        'Threads und Aufzeichnung',
        'Thread e registrazione',
        'Wątki i nagrywanie',
        'Потоки и запись',
        'スレッドと記録'),
    'Cópias e sincronização': (
        'Copies and synchronization',
        'Copias y sincronización',
        'Copies et synchronisation',
        'Kopien und Synchronisierung',
        'Copie e sincronizzazione',
        'Kopie i synchronizacja',
        'Копирование и синхронизация',
        'コピーと同期'),
    'Texturas e estado': (
        'Textures and state',
        'Texturas y estado',
        'Textures et état',
        'Texturen und Zustand',
        'Texture e stato',
        'Tekstury i stan',
        'Текстуры и состояние',
        'テクスチャと状態'),
    'Threads': (
        'Threads',
        'Hilos',
        'Threads',
        'Threads',
        'Thread',
        'Wątki',
        'Потоки',
        'スレッド'),
    'Memória e leitura da GPU': (
        'Memory and GPU readback',
        'Memoria y lectura de la GPU',
        'Mémoire et relecture GPU',
        'Speicher und GPU-Rücklesen',
        'Memoria e lettura dalla GPU',
        'Pamięć i odczyt z GPU',
        'Память и чтение из GPU',
        'メモリと GPU リードバック'),
    'Shaders e proteção': (
        'Shaders and protection',
        'Shaders y protección',
        'Shaders et protection',
        'Shader und Schutz',
        'Shader e protezione',
        'Shadery i ochrona',
        'Шейдеры и защита',
        'シェーダーと保護'),
    'Cache de regiões de memória': (
        'Memory region cache',
        'Caché de regiones de memoria',
        'Cache des régions mémoire',
        'Speicherregionen-Cache',
        'Cache delle regioni di memoria',
        'Pamięć podręczna regionów pamięci',
        'Кэш областей памяти',
        'メモリ領域キャッシュ'),
    'Saída rápida do rastreio de páginas': (
        'Fast exit from page tracking',
        'Salida rápida del rastreo de páginas',
        'Sortie rapide du suivi des pages',
        'Schneller Ausstieg aus der Seitenverfolgung',
        'Uscita rapida dal tracciamento pagine',
        'Szybkie wyjście ze śledzenia stron',
        'Быстрый выход из отслеживания страниц',
        'ページ追跡の高速終了'),
    'Limite de consulta de operações pendentes': (
        'Pending operations query limit',
        'Límite de consulta de operaciones pendientes',
        'Limite de requêtes des opérations en attente',
        'Abfragelimit für ausstehende Operationen',
        'Limite di interrogazione delle operazioni in sospeso',
        'Limit zapytań o oczekujące operacje',
        'Лимит запросов ожидающих операций',
        '保留中の操作の照会制限'),
    'Leitura rastreada por página': (
        'Tracked read per page',
        'Lectura rastreada por página',
        'Lecture suivie par page',
        'Verfolgtes Lesen pro Seite',
        'Lettura tracciata per pagina',
        'Śledzony odczyt na stronę',
        'Отслеживаемое чтение по страницам',
        'ページ単位の追跡読み取り'),
    'Páginas quentes': (
        'Hot pages',
        'Páginas calientes',
        'Pages chaudes',
        'Heiße Seiten',
        'Pagine calde',
        'Gorące strony',
        'Горячие страницы',
        'ホットページ'),
    'Janela em torno da falha de escrita': (
        'Window around the write fault',
        'Ventana alrededor del fallo de escritura',
        "Fenêtre autour de la faute d'écriture",
        'Fenster um den Schreibfehler',
        "Finestra attorno all'errore di scrittura",
        'Okno wokół błędu zapisu',
        'Окно вокруг ошибки записи',
        '書き込みフォールト周辺のウィンドウ'),
    'Escritas de memória na gravação de draws': (
        'Memory writes while recording draws',
        'Escrituras de memoria al grabar draws',
        "Écritures mémoire pendant l'enregistrement des draws",
        'Speicherschreibvorgänge bei der Draw-Aufzeichnung',
        'Scritture di memoria durante la registrazione dei draw',
        'Zapisy pamięci podczas nagrywania draws',
        'Запись в память при записи draw',
        'ドロー記録中のメモリ書き込み'),
    'Escritas do jogo em ordem': (
        'Game writes in order',
        'Escrituras del juego en orden',
        "Écritures du jeu dans l'ordre",
        'Spiel-Schreibvorgänge in Reihenfolge',
        'Scritture del gioco in ordine',
        'Zapisy gry po kolei',
        'Запись игры по порядку',
        'ゲームの書き込みを順序どおりに'),
    'Pipeline de draws em dois estágios': (
        'Two-stage draw pipeline',
        'Pipeline de draws en dos etapas',
        'Pipeline de draws à deux étages',
        'Zweistufige Draw-Pipeline',
        'Pipeline dei draw a due stadi',
        'Dwuetapowy potok draws',
        'Двухэтапный конвейер draw',
        '2 段階のドローパイプライン'),
    'Dispatches na thread de draws': (
        'Dispatches on the draw thread',
        'Dispatches en el hilo de draws',
        'Dispatches sur le thread de draws',
        'Dispatches im Draw-Thread',
        'Dispatch sul thread dei draw',
        'Dispatche w wątku draws',
        'Dispatch в потоке draw',
        'ドロースレッドでのディスパッチ'),
    'Draws indiretos na thread de draws': (
        'Indirect draws on the draw thread',
        'Draws indirectos en el hilo de draws',
        'Draws indirects sur le thread de draws',
        'Indirekte Draws im Draw-Thread',
        'Draw indiretti sul thread dei draw',
        'Pośrednie draws w wątku draws',
        'Косвенные draw в потоке draw',
        'ドロースレッドでの間接ドロー'),
    'Tarefas na thread de draws': (
        'Tasks on the draw thread',
        'Tareas en el hilo de draws',
        'Tâches sur le thread de draws',
        'Aufgaben im Draw-Thread',
        'Attività sul thread dei draw',
        'Zadania w wątku draws',
        'Задачи в потоке draw',
        'ドロースレッドでのタスク'),
    'Gravação Vulkan em thread própria': (
        'Vulkan recording on its own thread',
        'Grabación Vulkan en su propio hilo',
        'Enregistrement Vulkan sur son propre thread',
        'Vulkan-Aufzeichnung in eigenem Thread',
        'Registrazione Vulkan su thread dedicato',
        'Nagrywanie Vulkan we własnym wątku',
        'Запись Vulkan в отдельном потоке',
        '専用スレッドでの Vulkan 記録'),
    'Preparação de draws em workers': (
        'Draw preparation on workers',
        'Preparación de draws en workers',
        'Préparation des draws sur les workers',
        'Draw-Vorbereitung auf Workern',
        'Preparazione dei draw sui worker',
        'Przygotowanie draws w workerach',
        'Подготовка draw в рабочих потоках',
        'ワーカーでのドロー準備'),
    'Recursos preparados nos workers': (
        'Resources prepared on workers',
        'Recursos preparados en los workers',
        'Ressources préparées sur les workers',
        'Auf Workern vorbereitete Ressourcen',
        'Risorse preparate sui worker',
        'Zasoby przygotowane w workerach',
        'Ресурсы, подготовленные в рабочих потоках',
        'ワーカーで準備されたリソース'),
    'Entradas de draw adiantadas': (
        'Draw inputs ahead of time',
        'Entradas de draw adelantadas',
        'Entrées de draw anticipées',
        'Vorgezogene Draw-Eingaben',
        'Input dei draw anticipati',
        'Wcześniejsze dane wejściowe draws',
        'Опережающие входные данные draw',
        'ドロー入力の先行処理'),
    'Ajudante de texturas (causou bugs gráficos)': (
        'Texture helper (caused graphics bugs)',
        'Ayudante de texturas (causó errores gráficos)',
        'Assistant de textures (a causé des bugs graphiques)',
        'Textur-Helfer (verursachte Grafikfehler)',
        'Assistente texture (ha causato bug grafici)',
        'Pomocnik tekstur (powodował błędy grafiki)',
        'Помощник текстур (вызывал графические ошибки)',
        'テクスチャヘルパー(グラフィックバグの原因)'),
    'Prefetch de gravação': (
        'Recording prefetch',
        'Prefetch de grabación',
        "Prefetch d'enregistrement",
        'Aufzeichnungs-Prefetch',
        'Prefetch di registrazione',
        'Prefetch nagrywania',
        'Предвыборка записи',
        '記録のプリフェッチ'),
    'Uploads na thread de gravação': (
        'Uploads on the recording thread',
        'Subidas en el hilo de grabación',
        "Envois sur le thread d'enregistrement",
        'Uploads im Aufzeichnungs-Thread',
        'Upload sul thread di registrazione',
        'Przesyłanie w wątku nagrywania',
        'Загрузки в потоке записи',
        '記録スレッドでのアップロード'),
    'Cópias curtas na thread de gravação': (
        'Short copies on the recording thread',
        'Copias cortas en el hilo de grabación',
        "Copies courtes sur le thread d'enregistrement",
        'Kurze Kopien im Aufzeichnungs-Thread',
        'Copie brevi sul thread di registrazione',
        'Krótkie kopie w wątku nagrywania',
        'Короткие копии в потоке записи',
        '記録スレッドでの短いコピー'),
    'Cópias grandes em threads paralelas': (
        'Large copies on parallel threads',
        'Copias grandes en hilos paralelos',
        'Grandes copies sur des threads parallèles',
        'Große Kopien in parallelen Threads',
        'Copie grandi su thread paralleli',
        'Duże kopie w równoległych wątkach',
        'Большие копии в параллельных потоках',
        '並列スレッドでの大きなコピー'),
    'Cópias curtas em lote': (
        'Short copies in batches',
        'Copias cortas por lotes',
        'Copies courtes par lots',
        'Kurze Kopien im Stapel',
        'Copie brevi in batch',
        'Krótkie kopie w partiach',
        'Короткие копии пакетами',
        '短いコピーのバッチ処理'),
    'Fences assíncronas': (
        'Asynchronous fences',
        'Fences asíncronas',
        'Fences asynchrones',
        'Asynchrone Fences',
        'Fence asincrone',
        'Asynchroniczne fence',
        'Асинхронные fence',
        '非同期フェンス'),
    'Esperas de fence adiadas': (
        'Deferred fence waits',
        'Esperas de fence aplazadas',
        'Attentes de fence différées',
        'Verzögertes Warten auf Fences',
        'Attese di fence differite',
        'Odroczone oczekiwanie na fence',
        'Отложенное ожидание fence',
        'フェンス待機の遅延'),
    'Fences na thread Vulkan': (
        'Fences on the Vulkan thread',
        'Fences en el hilo Vulkan',
        'Fences sur le thread Vulkan',
        'Fences im Vulkan-Thread',
        'Fence sul thread Vulkan',
        'Fence w wątku Vulkan',
        'Fence в потоке Vulkan',
        'Vulkan スレッドでのフェンス'),
    'Upload sem trava': (
        'Lock-free upload',
        'Subida sin bloqueo',
        'Envoi sans verrou',
        'Upload ohne Sperre',
        'Upload senza blocco',
        'Przesyłanie bez blokady',
        'Загрузка без блокировки',
        'ロックなしアップロード'),
    'Anel de constantes': (
        'Constant ring',
        'Anillo de constantes',
        'Anneau de constantes',
        'Konstanten-Ring',
        'Anello di costanti',
        'Pierścień stałych',
        'Кольцо констант',
        '定数リング'),
    'Shader de cópia múltipla': (
        'Multi-copy shader',
        'Shader de copia múltiple',
        'Shader de copie multiple',
        'Mehrfachkopie-Shader',
        'Shader di copia multipla',
        'Shader wielokrotnego kopiowania',
        'Шейдер множественного копирования',
        'マルチコピーシェーダー'),
    'Cache de fetch shaders': (
        'Fetch shader cache',
        'Caché de fetch shaders',
        'Cache des fetch shaders',
        'Fetch-Shader-Cache',
        'Cache dei fetch shader',
        'Pamięć podręczna fetch shaderów',
        'Кэш fetch-шейдеров',
        'フェッチシェーダーキャッシュ'),
    'Cache de descritores de textura': (
        'Texture descriptor cache',
        'Caché de descriptores de textura',
        'Cache des descripteurs de texture',
        'Texturdeskriptor-Cache',
        'Cache dei descrittori di texture',
        'Pamięć podręczna deskryptorów tekstur',
        'Кэш дескрипторов текстур',
        'テクスチャ記述子キャッシュ'),
    'Cache de busca de imagens': (
        'Image lookup cache',
        'Caché de búsqueda de imágenes',
        "Cache de recherche d'images",
        'Bildsuch-Cache',
        'Cache di ricerca delle immagini',
        'Pamięć podręczna wyszukiwania obrazów',
        'Кэш поиска изображений',
        '画像検索キャッシュ'),
    'Memo de barreiras': (
        'Barrier memo',
        'Memo de barreras',
        'Mémo des barrières',
        'Barrieren-Memo',
        'Memo delle barriere',
        'Memo barier',
        'Мемо барьеров',
        'バリアのメモ'),
    'Memo de bind de texturas': (
        'Texture bind memo',
        'Memo de bind de texturas',
        'Mémo des binds de textures',
        'Textur-Bind-Memo',
        'Memo dei bind delle texture',
        'Memo wiązania tekstur',
        'Мемо привязки текстур',
        'テクスチャバインドのメモ'),
    'Memo de views de textura': (
        'Texture view memo',
        'Memo de vistas de textura',
        'Mémo des vues de texture',
        'Texturansicht-Memo',
        'Memo delle view delle texture',
        'Memo widoków tekstur',
        'Мемо представлений текстур',
        'テクスチャビューのメモ'),
    'Memo de estado de render': (
        'Render state memo',
        'Memo de estado de render',
        "Mémo de l'état de rendu",
        'Renderzustand-Memo',
        'Memo dello stato di rendering',
        'Memo stanu renderowania',
        'Мемо состояния рендера',
        'レンダー状態のメモ'),
    'Memo de conjuntos de textura': (
        'Texture set memo',
        'Memo de conjuntos de textura',
        'Mémo des ensembles de textures',
        'Textursatz-Memo',
        'Memo dei set di texture',
        'Memo zestawów tekstur',
        'Мемо наборов текстур',
        'テクスチャセットのメモ'),
    'Caminho rápido de UpdateImage': (
        'UpdateImage fast path',
        'Ruta rápida de UpdateImage',
        "Chemin rapide d'UpdateImage",
        'Schneller UpdateImage-Pfad',
        'Percorso rapido di UpdateImage',
        'Szybka ścieżka UpdateImage',
        'Быстрый путь UpdateImage',
        'UpdateImage の高速パス'),
    'Pipeline de draws': (
        'Draw pipeline',
        'Pipeline de draws',
        'Pipeline de draws',
        'Draw-Pipeline',
        'Pipeline dei draw',
        'Potok draws',
        'Конвейер draw',
        'ドローパイプライン'),
    'Prioridade alta nas threads da GPU': (
        'High priority on GPU threads',
        'Prioridad alta en los hilos de la GPU',
        'Priorité élevée pour les threads GPU',
        'Hohe Priorität für GPU-Threads',
        'Priorità alta sui thread GPU',
        'Wysoki priorytet wątków GPU',
        'Высокий приоритет потоков GPU',
        'GPU スレッドの高優先度'),
    'Fixar threads da GPU em núcleos': (
        'Pin GPU threads to CPU cores',
        'Fijar los hilos de la GPU a núcleos de CPU',
        'Épingler les threads GPU sur des cœurs CPU',
        'GPU-Threads auf CPU-Kerne fixieren',
        'Fissa i thread GPU ai core della CPU',
        'Przypnij wątki GPU do rdzeni CPU',
        'Закрепить потоки GPU за ядрами CPU',
        'GPU スレッドを CPU コアに固定'),
    'Prioridades das threads do jogo': (
        "Game thread priorities",
        'Prioridades de los hilos del juego',
        'Priorités des threads du jeu',
        'Prioritäten der Spiel-Threads',
        'Priorità dei thread del gioco',
        'Priorytety wątków gry',
        'Приоритеты потоков игры',
        'ゲームスレッドの優先度'),
    'Quadros em andamento': (
        'Frames in flight',
        'Fotogramas en curso',
        'Images en cours',
        'Frames in Bearbeitung',
        'Fotogrammi in corso',
        'Klatki w toku',
        'Кадры в обработке',
        '処理中のフレーム'),
    'Menos esperas entre estágios': (
        'Fewer waits between stages',
        'Menos esperas entre etapas',
        "Moins d'attentes entre étages",
        'Weniger Wartezeiten zwischen Stufen',
        'Meno attese tra gli stadi',
        'Mniej oczekiwania między etapami',
        'Меньше ожиданий между этапами',
        'ステージ間の待機を削減'),
    'Busca de dados sem bloquear': (
        'Non-blocking data fetch',
        'Búsqueda de datos sin bloqueo',
        'Lecture de données non bloquante',
        'Datenabruf ohne Blockieren',
        'Lettura dei dati non bloccante',
        'Pobieranie danych bez blokowania',
        'Получение данных без блокировки',
        'ブロックしないデータ取得'),
    'Timer de 1 ms': (
        '1 ms timer',
        'Temporizador de 1 ms',
        'Minuteur de 1 ms',
        '1-ms-Timer',
        'Timer da 1 ms',
        'Zegar 1 ms',
        'Таймер 1 мс',
        '1 ms タイマー'),
    'Sem limitação de energia': (
        'No power throttling',
        'Sin limitación de energía',
        "Sans limitation d'énergie",
        'Keine Energiedrosselung',
        'Nessuna limitazione energetica',
        'Bez ograniczania energii',
        'Без ограничения питания',
        '電力制限なし'),
    'Condition variables rápidas': (
        'Fast condition variables',
        'Condition variables rápidas',
        'Condition variables rapides',
        'Schnelle Condition Variables',
        'Condition variable veloci',
        'Szybkie zmienne warunkowe',
        'Быстрые условные переменные',
        '高速条件変数'),
    'Reaproveitar buffers de draws': (
        'Reuse draw buffers',
        'Reutilizar buffers de draws',
        'Réutiliser les tampons de draws',
        'Draw-Puffer wiederverwenden',
        'Riutilizza i buffer dei draw',
        'Ponowne użycie buforów draws',
        'Повторное использование буферов draw',
        'ドローバッファの再利用'),
    'Economias por draw': (
        'Per-draw savings',
        'Ahorros por draw',
        'Économies par draw',
        'Einsparungen pro Draw',
        'Risparmi per draw',
        'Oszczędności na draw',
        'Экономия на draw',
        'ドローごとの節約'),
    'Escritas ao lado de dados da GPU sem espera': (
        'Writes beside GPU data without waiting',
        'Escrituras junto a datos de la GPU sin espera',
        'Écritures à côté des données GPU sans attente',
        'Schreiben neben GPU-Daten ohne Warten',
        'Scritture accanto ai dati GPU senza attesa',
        'Zapisy obok danych GPU bez czekania',
        'Запись рядом с данными GPU без ожидания',
        'GPU データ隣接の書き込みを待機なしで'),
    'Resultados de DMA no fim do pipe': (
        'DMA results at end of pipe',
        'Resultados de DMA al final del pipe',
        'Résultats DMA en fin de pipe',
        'DMA-Ergebnisse am Pipe-Ende',
        'Risultati DMA a fine pipe',
        'Wyniki DMA na końcu potoku',
        'Результаты DMA в конце конвейера',
        'パイプ終端での DMA 結果'),
    'Cópia de imagens minúsculas (foco da mira)': (
        'Tiny image copy (aim focus)',
        'Copia de imágenes diminutas (enfoque de la mira)',
        'Copie des toutes petites images (mise au point de la visée)',
        'Kopie winziger Bilder (Zielfokus)',
        'Copia di immagini minuscole (messa a fuoco della mira)',
        'Kopia maleńkich obrazów (ostrość celownika)',
        'Копия крошечных изображений (фокус прицела)',
        '極小画像のコピー(照準フォーカス)'),
    'Leitura das cópias da GPU (NPCs pulando)': (
        'GPU copy readback (NPCs jumping)',
        'Lectura de las copias de la GPU (NPC saltando)',
        'Relecture des copies GPU (PNJ qui sautent)',
        'Rücklesen der GPU-Kopien (springende NPCs)',
        'Rilettura delle copie GPU (NPC che saltano)',
        'Odczyt kopii z GPU (skaczący NPC)',
        'Обратное чтение копий GPU (прыгающие NPC)',
        'GPU コピーの読み戻し (NPC が跳ねる)'),
    'Juntas do tecido em todos os tamanhos': (
        'Cloth joints for every cloth size',
        'Articulaciones de la tela en todos los tamaños',
        'Articulations du tissu pour toutes les tailles',
        'Stoffgelenke für alle Stoffgrößen',
        'Giunti del tessuto per tutte le dimensioni',
        'Stawy tkaniny we wszystkich rozmiarach',
        'Суставы ткани для всех размеров',
        'すべてのサイズの布のジョイント'),
    'Acesso direto à memória': (
        'Direct memory access',
        'Acceso directo a la memoria',
        'Accès direct à la mémoire',
        'Direkter Speicherzugriff',
        'Accesso diretto alla memoria',
        'Bezpośredni dostęp do pamięci',
        'Прямой доступ к памяти',
        'ダイレクトメモリアクセス'),
    'TSC nativo': (
        'Native TSC',
        'TSC nativo',
        'TSC natif',
        'Natives TSC',
        'TSC nativo',
        'Natywny TSC',
        'Нативный TSC',
        'ネイティブ TSC'),
    'Buffer grande de staging reservado': (
        'Large reserved staging buffer',
        'Búfer grande de staging reservado',
        'Grand tampon de staging réservé',
        'Großer reservierter Staging-Puffer',
        'Buffer di staging grande riservato',
        'Duży zarezerwowany bufor staging',
        'Большой зарезервированный staging-буфер',
        '予約済みの大きなステージングバッファ'),
    'Cache de pipelines': (
        'Pipeline cache',
        'Caché de pipelines',
        'Cache des pipelines',
        'Pipeline-Cache',
        'Cache delle pipeline',
        'Pamięć podręczna potoków',
        'Кэш конвейеров',
        'パイプラインキャッシュ'),
    'Binários de pipeline': (
        'Pipeline binaries',
        'Binarios de pipeline',
        'Binaires de pipeline',
        'Pipeline-Binärdateien',
        'Binari delle pipeline',
        'Pliki binarne potoków',
        'Двоичные файлы конвейеров',
        'パイプラインバイナリ'),
    'Prefetch de pipelines': (
        'Pipeline prefetch',
        'Prefetch de pipelines',
        'Prefetch des pipelines',
        'Pipeline-Prefetch',
        'Prefetch delle pipeline',
        'Prefetch potoków',
        'Предвыборка конвейеров',
        'パイプラインのプリフェッチ'),
    'Proteção da red zone': (
        'Red zone protection',
        'Protección de la red zone',
        'Protection de la red zone',
        'Red-Zone-Schutz',
        'Protezione della red zone',
        'Ochrona red zone',
        'Защита red zone',
        'レッドゾーン保護'),
    'Correção da chuva branca': (
        'White rain fix',
        'Corrección de la lluvia blanca',
        'Correction de la pluie blanche',
        'Korrektur des weißen Regens',
        'Correzione della pioggia bianca',
        'Poprawka białego deszczu',
        'Исправление белого дождя',
        '白い雨の修正'),
    'Contorno do tecido na GTX 900/10 (evita crash)': (
        'Cloth workaround on GTX 900/10 (avoids a crash)',
        'Solución de la tela en GTX 900/10 (evita un cierre)',
        'Contournement du tissu sur GTX 900/10 (évite un plantage)',
        'Stoff-Umgehung auf GTX 900/10 (verhindert Absturz)',
        'Aggiramento del tessuto su GTX 900/10 (evita un crash)',
        'Obejście tkanin na GTX 900/10 (zapobiega awarii)',
        'Обход ткани на GTX 900/10 (предотвращает вылет)',
        'GTX 900/10 の布の回避策 (クラッシュ防止)'),
    'Tela': (
        'Screen',
        'Pantalla',
        'Écran',
        'Bildschirm',
        'Schermo',
        'Ekran',
        'Экран',
        '画面'),
    'Camadas do HUD até as bordas (ultrawide)': (
        'HUD layers reach the screen edges (ultrawide)',
        'Capas del HUD hasta los bordes (ultrawide)',
        "Calques de l'interface jusqu'aux bords (ultrawide)",
        'HUD-Ebenen bis zum Bildrand (Ultrawide)',
        "Livelli dell'HUD fino ai bordi (ultrawide)",
        'Warstwy HUD do krawędzi ekranu (ultrawide)',
        'Слои HUD до краёв экрана (ultrawide)',
        'HUDのレイヤーを画面端まで表示 (ウルトラワイド)'),
    'Menu do jogo': (
        "Game menu",
        "Menú del juego",
        "Menu du jeu",
        "Spielmenü",
        "Menu del gioco",
        "Menu gry",
        "Меню игры",
        "ゲームのメニュー"),
    'Hooks do menu do jogo (botão Sair, Configurações de PC, lista de saves)': (
        "Game menu hooks (Quit button, PC Settings, save list)",
        "Hooks del menú del juego (botón Salir, Configuración de PC, lista de partidas)",
        "Hooks du menu du jeu (bouton Quitter, Paramètres PC, liste des sauvegardes)",
        "Hooks im Spielmenü (Beenden-Taste, PC-Einstellungen, Spielstandliste)",
        "Hook del menu del gioco (pulsante Esci, Impostazioni PC, elenco salvataggi)",
        "Hooki menu gry (przycisk Wyjdź, Ustawienia PC, lista zapisów)",
        "Хуки меню игры (кнопка выхода, настройки ПК, список сохранений)",
        "ゲームメニューのフック (終了ボタン、PC設定、セーブ一覧)"),
    'Página Configurações de PC': (
        "PC Settings page",
        "Página Configuración de PC",
        "Page Paramètres PC",
        "Seite PC-Einstellungen",
        "Pagina Impostazioni PC",
        "Strona Ustawienia PC",
        "Страница настроек ПК",
        "PC設定のページ"),
    'Lista de saves no menu do jogo': (
        "Save list in the game's menu",
        "Lista de partidas en el menú del juego",
        "Liste des sauvegardes dans le menu du jeu",
        "Spielstandliste im Spielmenü",
        "Elenco dei salvataggi nel menu del gioco",
        "Lista zapisów w menu gry",
        "Список сохранений в меню игры",
        "ゲームのメニューでのセーブ一覧"),
    'Otimizações recentes': (
        'Recent optimizations',
        'Optimizaciones recientes',
        'Optimisations récentes',
        'Neue Optimierungen',
        'Ottimizzazioni recenti',
        'Najnowsze optymalizacje',
        'Новые оптимизации',
        '最近の最適化'),
    'Page watchers sob demanda (512 MiB a menos de RAM)': (
        'Page watchers on demand (512 MiB less RAM)',
        'Vigilantes de páginas bajo demanda (512 MiB menos de RAM)',
        'Surveillance des pages à la demande (512 Mio de RAM en moins)',
        'Seitenwächter bei Bedarf (512 MiB weniger RAM)',
        'Controllo pagine su richiesta (512 MiB di RAM in meno)',
        'Nadzór stron na żądanie (512 MiB mniej RAM)',
        'Отслеживание страниц по запросу (на 512 МиБ меньше ОЗУ)',
        'ページ監視をオンデマンドで確保 (RAMを512 MiB削減)'),
    'Lock rápido da tabela de memória': (
        'Fast memory table lock',
        'Bloqueo rápido de la tabla de memoria',
        'Verrou rapide de la table mémoire',
        'Schnelle Sperre der Speichertabelle',
        'Blocco rapido della tabella di memoria',
        'Szybka blokada tabeli pamięci',
        'Быстрая блокировка таблицы памяти',
        'メモリテーブルの高速ロック'),
    'Busca rápida de locks, semáforos e threads': (
        'Fast lookup of locks, semaphores and threads',
        'Búsqueda rápida de bloqueos, semáforos e hilos',
        'Recherche rapide des verrous, sémaphores et threads',
        'Schnelle Suche nach Sperren, Semaphoren und Threads',
        'Ricerca rapida di lock, semafori e thread',
        'Szybkie wyszukiwanie blokad, semaforów i wątków',
        'Быстрый поиск блокировок, семафоров и потоков',
        'ロック・セマフォ・スレッドの高速検索'),
    'Busca direta de fences adiados': (
        'Direct lookup of deferred fences',
        'Búsqueda directa de fences diferidos',
        'Recherche directe des fences différés',
        'Direkte Suche verzögerter Fences',
        'Ricerca diretta dei fence differiti',
        'Bezpośrednie wyszukiwanie odroczonych fence',
        'Прямой поиск отложенных fence',
        '遅延フェンスの直接検索'),
    'Busca de imagens só na primeira página': (
        'Image lookup in the first page only',
        'Búsqueda de imágenes solo en la primera página',
        'Recherche d’images dans la première page seulement',
        'Bildsuche nur auf der ersten Seite',
        'Ricerca immagini solo nella prima pagina',
        'Wyszukiwanie obrazów tylko na pierwszej stronie',
        'Поиск изображений только на первой странице',
        '最初のページのみで画像を検索'),
    'Staging das cópias do tamanho da cópia': (
        'Copy staging sized to the copy',
        'Staging de copias del tamaño de la copia',
        'Tampon des copies à la taille de la copie',
        'Kopierpuffer in Kopiergröße',
        'Staging delle copie della dimensione della copia',
        'Bufor kopii o rozmiarze kopii',
        'Буфер копирования по размеру копии',
        'コピーサイズに合わせたステージング'),
    'Ritmo de quadros estável após engasgos': (
        'Even frame pacing after hitches',
        'Ritmo de fotogramas estable tras tirones',
        'Rythme d’images régulier après les saccades',
        'Gleichmäßiges Frame-Pacing nach Rucklern',
        'Ritmo dei fotogrammi stabile dopo gli scatti',
        'Równe tempo klatek po przycięciach',
        'Ровный темп кадров после подтормаживаний',
        'カクつき後のフレーム間隔を安定化'),
    'Aquecer só os 1.000 shaders mais recentes (menos RAM)': (
        'Warm up only the 1,000 most recent shaders (less RAM)',
        'Precargar solo los 1.000 shaders más recientes (menos RAM)',
        'Préchauffer seulement les 1 000 shaders les plus récents (moins de RAM)',
        'Nur die 1.000 neuesten Shader vorladen (weniger RAM)',
        'Precaricare solo i 1.000 shader più recenti (meno RAM)',
        'Wstępnie ładuj tylko 1000 najnowszych shaderów (mniej RAM)',
        'Прогревать только 1000 последних шейдеров (меньше ОЗУ)',
        '最近の1,000個のシェーダーのみ事前読み込み (RAM削減)'),
    'Duas threads no aquecimento de shaders (NVIDIA)': (
        'Two threads for the shader warm-up (NVIDIA)',
        'Dos hilos para la precarga de shaders (NVIDIA)',
        'Deux threads pour le préchauffage des shaders (NVIDIA)',
        'Zwei Threads für das Shader-Vorladen (NVIDIA)',
        'Due thread per il precaricamento degli shader (NVIDIA)',
        'Dwa wątki do wstępnego ładowania shaderów (NVIDIA)',
        'Два потока для прогрева шейдеров (NVIDIA)',
        'シェーダー事前読み込みに2スレッド (NVIDIA)'),
    'Workers de jobs ociosos esperam 1 ms (não 10)': (
        'Idle job workers wait 1 ms (not 10)',
        'Los workers de trabajos inactivos esperan 1 ms (no 10)',
        'Les workers de tâches inactifs attendent 1 ms (pas 10)',
        'Untätige Job-Worker warten 1 ms (nicht 10)',
        'I worker dei job inattivi attendono 1 ms (non 10)',
        'Bezczynne wątki zadań czekają 1 ms (nie 10)',
        'Простаивающие обработчики задач ждут 1 мс (не 10)',
        '待機中のジョブワーカーは1 ms待機 (10 msではなく)'),
    'Envios à GPU pela thread de gravação Vulkan': (
        'GPU submissions on the Vulkan recording thread',
        'Envíos a la GPU desde el hilo de grabación de Vulkan',
        'Envois au GPU par le thread d’enregistrement Vulkan',
        'GPU-Übermittlungen durch den Vulkan-Aufnahme-Thread',
        'Invii alla GPU dal thread di registrazione Vulkan',
        'Wysyłanie do GPU przez wątek nagrywania Vulkan',
        'Отправка в GPU из потока записи Vulkan',
        'Vulkan記録スレッドからのGPU送信'),
    'Telas de loading sem limite de FPS (carrega mais rápido)': (
        'Loading screens without the FPS limit (faster loads)',
        'Pantallas de carga sin límite de FPS (carga más rápida)',
        'Écrans de chargement sans limite de FPS (chargement plus rapide)',
        'Ladebildschirme ohne FPS-Limit (schnelleres Laden)',
        'Schermate di caricamento senza limite di FPS (caricamento più rapido)',
        'Ekrany ładowania bez limitu FPS (szybsze wczytywanie)',
        'Экраны загрузки без ограничения FPS (быстрее загрузка)',
        'ロード画面で FPS 制限を解除 (ロードが速くなる)'),
    'Login de pacotes em lote no loading (carrega mais rápido)': (
        'Batched package login on loading screens (faster loads)',
        'Login de paquetes por lotes en la carga (carga más rápida)',
        'Connexion des paquets par lots au chargement (chargement plus rapide)',
        'Paket-Login gebündelt beim Laden (schnelleres Laden)',
        'Login dei pacchetti in blocco durante il caricamento (caricamento più rapido)',
        'Logowanie pakietów zbiorczo podczas wczytywania (szybsze wczytywanie)',
        'Пакетный вход пакетов при загрузке (быстрее загрузка)',
        'ロード中にパッケージのログインを一括処理 (ロードが速くなる)'),
    'Enviar o quadro à GPU quando ela fica sem trabalho (exceto AMD)': (
        'Send the frame to the GPU when it runs out of work (not on AMD)',
        'Enviar el fotograma a la GPU cuando se queda sin trabajo (excepto AMD)',
        'Envoyer l’image à la GPU quand elle n’a plus de travail (sauf AMD)',
        'Bild an die GPU senden, wenn sie keine Arbeit mehr hat (außer AMD)',
        'Inviare il frame alla GPU quando rimane senza lavoro (tranne AMD)',
        'Wysyłaj klatkę do GPU, gdy nie ma już pracy (oprócz AMD)',
        'Отправлять кадр в GPU, когда у неё кончается работа (кроме AMD)',
        'GPUの作業がなくなったらフレームを送信 (AMD以外)'),
}

# Controls window: the keyboard and mouse maps the game reads from tlou.ini (key_map, mouse_map:
# "<action>=<SDL key or mouse name>,...", gow3_pc/src/runtime_pad.c apply_button_map), written
# complete like the in-game menu's Controls tab. (group, [(action, label, keys only)]).
CONTROLS = [
    ("Movimento", [("ls_up", "Andar para frente", True), ("ls_down", "Andar para trás", True),
                   ("ls_left", "Andar para a esquerda", True), ("ls_right", "Andar para a direita", True),
                   ("walk", "Andar devagar", True)]),
    ("Câmera", [("rs_up", "Olhar para cima", True), ("rs_down", "Olhar para baixo", True),
                ("rs_left", "Olhar para a esquerda", True), ("rs_right", "Olhar para a direita", True)]),
    ("Botões", [("cross", "Xis (×)", False), ("circle", "Círculo (○)", False), ("square", "Quadrado (□)", False),
                ("triangle", "Triângulo (△)", False), ("l1", "L1", False), ("r1", "R1", False),
                ("l2", "L2 (mirar)", False), ("r2", "R2 (atirar)", False), ("l3", "L3", False), ("r3", "R3", False),
                ("options", "Options (pausa)", False), ("touchpad_left", "Touchpad, lado esquerdo", False),
                ("touchpad_right", "Touchpad, lado direito", False), ("shake", "Agitar o controle (lanterna)", False)]),
    ("Direcional", [("up", "Cima", False), ("down", "Baixo", False), ("left", "Esquerda", False),
                    ("right", "Direita", False)]),
]
# runtime_pad.c's defaults: [(kind, name)], kind "key" (SDL scancode name) or "mouse".
DEFAULT_CONTROLS = {
    "ls_up": [("key", "W"), ("key", "Up")], "ls_down": [("key", "S"), ("key", "Down")],
    "ls_left": [("key", "A"), ("key", "Left")], "ls_right": [("key", "D"), ("key", "Right")],
    "walk": [("key", "Left Ctrl")],
    "rs_up": [], "rs_down": [], "rs_left": [], "rs_right": [],
    "cross": [("key", "Space"), ("key", "Return")], "circle": [("key", "C")], "square": [("key", "F")],
    "triangle": [("key", "E")], "l1": [("key", "Left Shift")], "r1": [("key", "Tab")], "l2": [("mouse", "right")],
    "r2": [("mouse", "left")], "l3": [("key", "V")], "r3": [("key", "T")],
    "options": [("key", "Escape"), ("key", "Backspace")], "touchpad_left": [("key", "CapsLock")],
    "touchpad_right": [], "shake": [("key", "G")],
    "up": [("key", "3")], "down": [("key", "4")], "left": [("key", "1"), ("mouse", "wheel_down")],
    "right": [("key", "2"), ("mouse", "wheel_up")],
}
CONTROL_SLOTS = 2   # sources per action, as in the in-game menu
MOUSE_NAMES = {"left": "Botão esquerdo do mouse", "right": "Botão direito do mouse", "middle": "Botão do meio do mouse",
               "x1": "Botão lateral 1 do mouse", "x2": "Botão lateral 2 do mouse",
               "wheel_up": "Roda do mouse para cima", "wheel_down": "Roda do mouse para baixo"}
MOUSE_BUTTONS = {1: "left", 2: "middle", 3: "right", 4: "x1", 5: "x2", 8: "x1", 9: "x2"}   # Tk's numbers
# Keys by Windows scan code (set 1), as SDL names them; "," cannot be bound (it separates the entries).
SCAN_NAMES = {0x01: "Escape", 0x0C: "-", 0x0D: "=", 0x0E: "Backspace", 0x0F: "Tab", 0x1A: "[", 0x1B: "]",
              0x1C: "Return", 0x1D: "Left Ctrl", 0x27: ";", 0x28: "'", 0x29: "`", 0x2A: "Left Shift", 0x2B: "\\",
              0x34: ".", 0x35: "/", 0x36: "Right Shift", 0x37: "Keypad *", 0x38: "Left Alt", 0x39: "Space",
              0x3A: "CapsLock", 0x45: "Numlock", 0x46: "ScrollLock", 0x4A: "Keypad -", 0x4E: "Keypad +",
              0x53: "Keypad .", 0x57: "F11", 0x58: "F12"}
SCAN_NAMES.update({0x02 + i: str((i + 1) % 10) for i in range(10)})
SCAN_NAMES.update({0x10 + i: c for i, c in enumerate("QWERTYUIOP")})
SCAN_NAMES.update({0x1E + i: c for i, c in enumerate("ASDFGHJKL")})
SCAN_NAMES.update({0x2C + i: c for i, c in enumerate("ZXCVBNM")})
SCAN_NAMES.update({0x3B + i: f"F{i + 1}" for i in range(10)})
SCAN_NAMES.update({scan: f"Keypad {n}" for scan, n in zip((0x47, 0x48, 0x49, 0x4B, 0x4C, 0x4D, 0x4F, 0x50, 0x51, 0x52),
                                                          "7894561230")})
# Keys Tk tells apart by name (sides, the extended keys); the rest go by scan code.
KEYSYM_NAMES = {"Control_L": "Left Ctrl", "Control_R": "Right Ctrl", "Shift_L": "Left Shift", "Shift_R": "Right Shift",
                "Alt_L": "Left Alt", "Alt_R": "Right Alt", "Win_L": "Left GUI", "Win_R": "Right GUI", "App": "Application",
                "Up": "Up", "Down": "Down", "Left": "Left", "Right": "Right", "Insert": "Insert", "Home": "Home",
                "End": "End", "Prior": "PageUp", "Next": "PageDown", "KP_Enter": "Keypad Enter", "KP_Divide": "Keypad /",
                "Pause": "Pause", "Print": "PrintScreen"}
KEY_LABELS = {"Space": "Espaço", "Left Ctrl": "Ctrl esquerdo", "Right Ctrl": "Ctrl direito", "Left Shift": "Shift esquerdo",
              "Right Shift": "Shift direito", "Left Alt": "Alt esquerdo", "Right Alt": "Alt direito",
              "Up": "↑", "Down": "↓", "Left": "←", "Right": "→", "Return": "Enter", "Escape": "Esc"}
# Linux key mapping for the Linux port. The game resolves key_map entries with
# SDL_GetScancodeFromName, so everything below is the SDL scancode name of the key. The tables are
# produced from SDL3's own mapping code: the position table is SDL3's
# xfree86_scancode_table2, the one its X11 and Wayland drivers use, and the keysym/character tables
# follow SDL3's SDL_GetScancodeFromKeySym path. Binds are therefore layout-independent: a Spanish,
# AZERTY or US board all write the same key_map for the same physical key.
LINUX_XFREE86_2 = {
    # index = X11 key code - 8 (Tk's event.keycode on the X11 backend) = Linux input key code.
    1: "Escape", 2: "1", 3: "2", 4: "3", 5: "4", 6: "5", 7: "6", 8: "7", 9: "8", 10: "9", 11: "0", 12: "-",
    13: "=", 14: "Backspace", 15: "Tab", 16: "Q", 17: "W", 18: "E", 19: "R", 20: "T", 21: "Y", 22: "U", 23: "I", 24: "O",
    25: "P", 26: "[", 27: "]", 28: "Return", 29: "Left Ctrl", 30: "A", 31: "S", 32: "D", 33: "F", 34: "G", 35: "H", 36: "J",
    37: "K", 38: "L", 39: ";", 40: "'", 41: "`", 42: "Left Shift", 43: "\\", 44: "Z", 45: "X", 46: "C", 47: "V", 48: "B",
    49: "N", 50: "M", 51: ",", 52: ".", 53: "/", 54: "Right Shift", 55: "Keypad *", 56: "Left Alt", 57: "Space", 58: "CapsLock", 59: "F1", 60: "F2",
    61: "F3", 62: "F4", 63: "F5", 64: "F6", 65: "F7", 66: "F8", 67: "F9", 68: "F10", 69: "Numlock", 70: "ScrollLock", 71: "Keypad 7", 72: "Keypad 8",
    73: "Keypad 9", 74: "Keypad -", 75: "Keypad 4", 76: "Keypad 5", 77: "Keypad 6", 78: "Keypad +", 79: "Keypad 1", 80: "Keypad 2", 81: "Keypad 3", 82: "Keypad 0", 83: "Keypad .", 84: "Right Alt",
    85: "ModeSwitch", 86: "NonUSBackslash", 87: "F11", 88: "F12", 89: "International 1", 90: "Language 3", 91: "Language 4", 92: "International 4", 93: "International 2", 94: "International 5", 96: "Keypad Enter", 97: "Right Ctrl",
    98: "Keypad /", 99: "PrintScreen", 100: "Right Alt", 102: "Home", 103: "Up", 104: "PageUp", 105: "Left", 106: "Right", 107: "End", 108: "Down", 109: "PageDown", 110: "Insert",
    111: "Delete", 113: "Mute", 114: "VolumeDown", 115: "VolumeUp", 116: "Power", 117: "Keypad =", 118: "Keypad +/-", 119: "Pause", 121: "Keypad .", 122: "Language 1", 123: "Language 2", 124: "International 3",
    125: "Left GUI", 126: "Right GUI", 127: "Menu", 128: "Cancel", 129: "Again", 131: "Undo", 132: "Front", 133: "Copy", 135: "Paste", 136: "Find", 137: "Cut", 138: "Help",
    139: "Menu", 142: "Sleep", 156: "AC Bookmarks", 158: "AC Back", 159: "AC Forward", 161: "Eject", 162: "Eject", 163: "MediaTrackNext", 164: "MediaPlayPause", 165: "MediaTrackPrevious", 166: "MediaStop", 167: "MediaRecord",
    168: "MediaRewind", 171: "F13", 172: "AC Home", 173: "AC Refresh", 179: "Keypad (", 180: "Keypad )", 181: "AC New", 182: "Again", 183: "F13", 184: "F14", 185: "F15", 186: "F16",
    187: "F17", 188: "F18", 189: "F19", 190: "F20", 191: "F21", 192: "F22", 193: "F23", 194: "F24", 195: "ModeSwitch", 200: "MediaPlay", 201: "MediaPause", 206: "AC Close",
    207: "MediaPlay", 208: "MediaFastForward", 210: "PrintScreen", 217: "AC Search", 223: "Cancel", 226: "MediaSelect", 234: "AC Save",
}

# Named keys: the X keysym name Tk reports (group 0, level 0 - the same level SDL reads) -> SDL
# name. Covers the keys with no character of their own (arrows, F keys, keypad, modifiers, media).
LINUX_KEYSYM_NAMES = {

    "0": "0", "1": "1", "2": "2", "3": "3", "4": "4", "5": "5",
    "6": "6", "7": "7", "8": "8", "9": "9", "A": "A", "Alt_L": "Left Alt",
    "Alt_R": "Right Alt", "B": "B", "BackSpace": "Backspace", "C": "C", "Cancel": "Cancel", "Caps_Lock": "CapsLock",
    "Control_L": "Left Ctrl", "Control_R": "Right Ctrl", "D": "D", "Delete": "Delete", "Down": "Down", "E": "E",
    "End": "End", "Escape": "Escape", "Execute": "Execute", "F": "F", "F1": "F1", "F10": "F10",
    "F11": "F11", "F12": "F12", "F13": "F13", "F14": "F14", "F15": "F15", "F16": "F16",
    "F17": "F17", "F18": "F18", "F19": "F19", "F2": "F2", "F20": "F20", "F21": "F21",
    "F22": "F22", "F23": "F23", "F24": "F24", "F3": "F3", "F4": "F4", "F5": "F5",
    "F6": "F6", "F7": "F7", "F8": "F8", "F9": "F9", "Find": "Find", "G": "G",
    "H": "H", "Hangul": "Language 1", "Hangul_Hanja": "Language 2", "Help": "Help", "Henkan_Mode": "International 4", "Hiragana": "Language 4",
    "Hiragana_Katakana": "International 2", "Home": "Home", "Hyper_R": "Menu", "I": "I", "ISO_Group_Shift": "ModeSwitch", "ISO_Left_Tab": "Tab",
    "ISO_Level3_Shift": "Right Alt", "Insert": "Insert", "J": "J", "K": "K", "KP_0": "Keypad 0", "KP_1": "Keypad 1",
    "KP_2": "Keypad 2", "KP_3": "Keypad 3", "KP_4": "Keypad 4", "KP_5": "Keypad 5", "KP_6": "Keypad 6", "KP_7": "Keypad 7",
    "KP_8": "Keypad 8", "KP_9": "Keypad 9", "KP_Add": "Keypad +", "KP_Begin": "Keypad 5", "KP_Decimal": "Keypad .", "KP_Delete": "Keypad .",
    "KP_Divide": "Keypad /", "KP_Down": "Keypad 2", "KP_End": "Keypad 1", "KP_Enter": "Keypad Enter", "KP_Equal": "Keypad =", "KP_Home": "Keypad 7",
    "KP_Insert": "Keypad 0", "KP_Left": "Keypad 4", "KP_Multiply": "Keypad *", "KP_Next": "Keypad 3", "KP_Prior": "Keypad 9", "KP_Right": "Keypad 6",
    "KP_Separator": "Keypad ,", "KP_Subtract": "Keypad -", "KP_Up": "Keypad 8", "Katakana": "Language 3", "L": "L", "Left": "Left",
    "M": "M", "Menu": "Menu", "Meta_L": "Left GUI", "Meta_R": "Right GUI", "Muhenkan": "International 5", "N": "N",
    "Next": "PageDown", "Num_Lock": "Numlock", "O": "O", "P": "P", "Pause": "Pause", "Print": "PrintScreen",
    "Prior": "PageUp", "Q": "Q", "R": "R", "Redo": "Again", "Return": "Return", "Right": "Right",
    "S": "S", "Scroll_Lock": "ScrollLock", "Shift_L": "Left Shift", "Shift_R": "Right Shift", "SunFront": "Front", "SunProps": "AC Properties",
    "Super_L": "Left GUI", "Super_R": "Right GUI", "Sys_Req": "SysReq", "T": "T", "Tab": "Tab", "U": "U",
    "Undo": "Undo", "Up": "Up", "V": "V", "W": "W", "X": "X", "XF86AudioChannelMode": "ModeSwitch",
    "XF86AudioForward": "MediaFastForward", "XF86AudioLowerVolume": "VolumeDown", "XF86AudioMedia": "MediaSelect", "XF86AudioMute": "Mute", "XF86AudioNext": "MediaTrackNext", "XF86AudioPause": "MediaPause",
    "XF86AudioPlay": "MediaPlayPause", "XF86AudioPrev": "MediaTrackPrevious", "XF86AudioRaiseVolume": "VolumeUp", "XF86AudioRecord": "MediaRecord", "XF86AudioRewind": "MediaRewind", "XF86AudioStop": "MediaStop",
    "XF86Back": "AC Back", "XF86ChannelDown": "ChannelDown", "XF86ChannelUp": "ChannelUp", "XF86Close": "AC Exit", "XF86Copy": "Copy", "XF86Cut": "Cut",
    "XF86Eject": "Eject", "XF86Exit": "AC Exit", "XF86Favorites": "AC Bookmarks", "XF86Forward": "AC Forward", "XF86HomePage": "AC Home", "XF86Launch5": "F14",
    "XF86Launch6": "F15", "XF86Launch7": "F16", "XF86Launch8": "F17", "XF86Launch9": "F18", "XF86MediaPlayPause": "MediaPlayPause", "XF86MenuKB": "Menu",
    "XF86New": "AC New", "XF86Open": "AC Open", "XF86Paste": "Paste", "XF86PowerOff": "Power", "XF86Reload": "AC Refresh", "XF86Save": "AC Save",
    "XF86Search": "AC Search", "XF86Sleep": "Sleep", "XF86Tools": "F13", "XF86WakeUp": "Wake", "Y": "Y", "Z": "Z",
    "a": "A", "apostrophe": "'", "b": "B", "backslash": "\\", "bracketleft": "[", "bracketright": "]",
    "c": "C", "comma": ",", "d": "D", "e": "E", "equal": "=", "f": "F",
    "g": "G", "grave": "`", "h": "H", "i": "I", "j": "J", "k": "K",
    "l": "L", "less": "NonUSBackslash", "m": "M", "minus": "-", "n": "N", "o": "O",
    "p": "P", "period": ".", "plusminus": "Keypad +/-", "q": "Q", "r": "R", "s": "S",
    "semicolon": ";", "slash": "/", "space": "Space", "t": "T", "u": "U", "v": "V",
    "w": "W", "x": "X", "y": "Y", "z": "Z",
}

# Single characters Tk reports -> SDL name; fallback for when event.keycode is not usable.
# (Accented characters are not listed: SDL has no keysym for them, the physical key covers them.)
LINUX_CHAR_NAMES = {

    "\t": "Tab", "\n": "Return", " ": "Space", "'": "'", ",": ",", "-": "-", ".": ".", "/": "/", "0": "0", "1": "1", "2": "2", "3": "3", "4": "4", "5": "5",
    "6": "6", "7": "7", "8": "8", "9": "9", ";": ";", "<": "NonUSBackslash", "=": "=", "A": "A", "B": "B", "C": "C", "D": "D", "E": "E", "F": "F", "G": "G",
    "H": "H", "I": "I", "J": "J", "K": "K", "L": "L", "M": "M", "N": "N", "O": "O", "P": "P", "Q": "Q", "R": "R", "S": "S", "T": "T", "U": "U",
    "V": "V", "W": "W", "X": "X", "Y": "Y", "Z": "Z", "[": "[", "\\": "\\", "]": "]", "`": "`", "a": "A", "b": "B", "c": "C", "d": "D", "e": "E",
    "f": "F", "g": "G", "h": "H", "i": "I", "j": "J", "k": "K", "l": "L", "m": "M", "n": "N", "o": "O", "p": "P", "q": "Q", "r": "R", "s": "S",
    "t": "T", "u": "U", "v": "V", "w": "W", "x": "X", "y": "Y", "z": "Z",
}

# Scancode names that type a character: when position and keysym disagree, SDL keeps the physical
# position for these and follows the keysym for the rest (SDL3 X11_InitKeyboard).
LINUX_CHAR_SC = frozenset({

    "A", "B", "C", "D", "E", "F", "G", "H", "I", "J",
    "K", "L", "M", "N", "O", "P", "Q", "R", "S", "T",
    "U", "V", "W", "X", "Y", "Z", "1", "2", "3", "4",
    "5", "6", "7", "8", "9", "0", "Return", "Escape", "Backspace", "Tab",
    "Space", "-", "=", "[", "]", "\\", "#", ";", "'", "`",
    ",", ".", "/",
})
CONTROL_TEXT = {
    'Teclado e mouse': ('Keyboard and mouse', 'Teclado y ratón', 'Clavier et souris', 'Tastatur und Maus',
                        'Tastiera e mouse', 'Klawiatura i mysz', 'Клавиатура и мышь', 'キーボードとマウス'),
    'Mouse': ('Mouse', 'Ratón', 'Souris', 'Maus', 'Mouse', 'Mysz', 'Мышь', 'マウス'),
    'Clique numa caixa e pressione a tecla ou o botão do mouse. Esc cancela, Delete limpa.\n'
    'Movimento e câmera aceitam só teclas. Vale na próxima vez que o jogo abrir.': (
        'Click a box and press the key or mouse button. Esc cancels, Delete clears.\n'
        'Movement and camera take keys only. Takes effect the next time the game starts.',
        'Haz clic en una casilla y pulsa la tecla o el botón del ratón. Esc cancela, Supr borra.\n'
        'Movimiento y cámara solo aceptan teclas. Se aplica la próxima vez que se abra el juego.',
        'Cliquez sur une case puis appuyez sur la touche ou le bouton de la souris. Échap annule, Suppr efface.\n'
        'Déplacement et caméra : touches uniquement. S\'applique au prochain lancement du jeu.',
        'Feld anklicken, dann Taste oder Maustaste drücken. Esc bricht ab, Entf löscht.\n'
        'Bewegung und Kamera nur mit Tasten. Gilt beim nächsten Spielstart.',
        'Fai clic su una casella e premi il tasto o il pulsante del mouse. Esc annulla, Canc cancella.\n'
        'Movimento e telecamera accettano solo tasti. Vale al prossimo avvio del gioco.',
        'Kliknij pole i naciśnij klawisz lub przycisk myszy. Esc anuluje, Delete czyści.\n'
        'Ruch i kamera tylko z klawiatury. Działa od następnego uruchomienia gry.',
        'Щёлкните поле и нажмите клавишу или кнопку мыши. Esc — отмена, Delete — очистить.\n'
        'Движение и камера — только клавиши. Действует при следующем запуске игры.',
        '枠をクリックしてキーかマウスボタンを押してください。Esc で取り消し、Delete で解除。\n'
        '移動とカメラはキーのみ。次回ゲーム起動時に反映されます。'),
    'Vale na próxima vez que o jogo abrir.': (
        'Takes effect the next time the game starts.', 'Se aplica la próxima vez que se abra el juego.',
        'S\'applique au prochain lancement du jeu.', 'Gilt beim nächsten Spielstart.',
        'Vale al prossimo avvio del gioco.', 'Działa od następnego uruchomienia gry.',
        'Действует при следующем запуске игры.', '次回ゲーム起動時に反映されます。'),
    'Pressione...': ('Press...', 'Pulsa...', 'Appuyez...', 'Taste drücken...', 'Premi...', 'Naciśnij...',
                     'Нажмите...', '入力待ち...'),
    'Movimento': ('Movement', 'Movimiento', 'Déplacement', 'Bewegung', 'Movimento', 'Ruch', 'Движение', '移動'),
    'Câmera': ('Camera', 'Cámara', 'Caméra', 'Kamera', 'Telecamera', 'Kamera', 'Камера', 'カメラ'),
    'Botões': ('Buttons', 'Botones', 'Boutons', 'Tasten', 'Pulsanti', 'Przyciski', 'Кнопки', 'ボタン'),
    'Direcional': ('D-pad', 'Cruceta', 'Croix directionnelle', 'Steuerkreuz', 'Croce direzionale', 'Krzyżak',
                   'Крестовина', '方向キー'),
    'Andar para frente': ('Move forward', 'Avanzar', 'Avancer', 'Vorwärts', 'Avanti', 'Do przodu', 'Вперёд', '前進'),
    'Andar para trás': ('Move back', 'Retroceder', 'Reculer', 'Rückwärts', 'Indietro', 'Do tyłu', 'Назад', '後退'),
    'Andar para a esquerda': ('Move left', 'Moverse a la izquierda', 'Aller à gauche', 'Nach links', 'Sinistra',
                              'W lewo', 'Влево', '左へ移動'),
    'Andar para a direita': ('Move right', 'Moverse a la derecha', 'Aller à droite', 'Nach rechts', 'Destra',
                             'W prawo', 'Вправо', '右へ移動'),
    'Andar devagar': ('Walk', 'Caminar', 'Marcher', 'Gehen', 'Camminare', 'Chód', 'Шагом', '歩く'),
    'Tecla de andar': ('Walk key', 'Tecla de caminar', 'Touche de marche', 'Geh-Taste', 'Tasto per camminare',
                       'Klawisz chodu', 'Клавиша ходьбы', '歩きキー'),
    'Segurar a tecla': ('Hold the key', 'Mantener la tecla', 'Maintenir la touche', 'Taste halten',
                        'Tieni premuto il tasto', 'Przytrzymaj klawisz', 'Удерживать клавишу', 'キーを押し続ける'),
    'Alternar ao apertar': ('Toggle on press', 'Alternar al pulsar', 'Basculer à chaque appui', 'Bei Druck umschalten',
                            'Alterna alla pressione', 'Przełącz naciśnięciem', 'Переключать нажатием',
                            '押すたびに切り替え'),
    'Velocidade ao andar (quanto o analógico esquerdo vai)': (
        'Walk speed (how far the left stick goes)', 'Velocidad al caminar (cuánto se mueve el stick izquierdo)',
        'Vitesse de marche (course du stick gauche)', 'Gehtempo (wie weit der linke Stick geht)',
        'Velocità camminando (quanto va lo stick sinistro)', 'Prędkość chodu (wychylenie lewej gałki)',
        'Скорость шага (отклонение левого стика)', '歩く速さ (左スティックの倒し具合)'),
    'Olhar para cima': ('Look up', 'Mirar arriba', 'Regarder en haut', 'Nach oben schauen', 'Guarda su',
                        'Patrz w górę', 'Смотреть вверх', '上を見る'),
    'Olhar para baixo': ('Look down', 'Mirar abajo', 'Regarder en bas', 'Nach unten schauen', 'Guarda giù',
                         'Patrz w dół', 'Смотреть вниз', '下を見る'),
    'Olhar para a esquerda': ('Look left', 'Mirar a la izquierda', 'Regarder à gauche', 'Nach links schauen',
                              'Guarda a sinistra', 'Patrz w lewo', 'Смотреть влево', '左を見る'),
    'Olhar para a direita': ('Look right', 'Mirar a la derecha', 'Regarder à droite', 'Nach rechts schauen',
                             'Guarda a destra', 'Patrz w prawo', 'Смотреть вправо', '右を見る'),
    'Xis (×)': ('Cross (×)', 'Equis (×)', 'Croix (×)', 'Kreuz (×)', 'Croce (×)', 'Krzyżyk (×)', 'Крест (×)', 'バツ (×)'),
    'Círculo (○)': ('Circle (○)', 'Círculo (○)', 'Rond (○)', 'Kreis (○)', 'Cerchio (○)', 'Kółko (○)', 'Круг (○)',
                    'マル (○)'),
    'Quadrado (□)': ('Square (□)', 'Cuadrado (□)', 'Carré (□)', 'Quadrat (□)', 'Quadrato (□)', 'Kwadrat (□)',
                     'Квадрат (□)', 'シカク (□)'),
    'Triângulo (△)': ('Triangle (△)', 'Triángulo (△)', 'Triangle (△)', 'Dreieck (△)', 'Triangolo (△)',
                      'Trójkąt (△)', 'Треугольник (△)', 'サンカク (△)'),
    'L2 (mirar)': ('L2 (aim)', 'L2 (apuntar)', 'L2 (viser)', 'L2 (zielen)', 'L2 (mirare)', 'L2 (celowanie)',
                   'L2 (прицел)', 'L2 (構える)'),
    'R2 (atirar)': ('R2 (fire)', 'R2 (disparar)', 'R2 (tirer)', 'R2 (schießen)', 'R2 (sparare)', 'R2 (strzał)',
                    'R2 (выстрел)', 'R2 (撃つ)'),
    'Options (pausa)': ('Options (pause)', 'Options (pausa)', 'Options (pause)', 'Options (Pause)', 'Options (pausa)',
                        'Options (pauza)', 'Options (пауза)', 'OPTIONS (ポーズ)'),
    'Touchpad, lado esquerdo': ('Touchpad, left side', 'Panel táctil, lado izquierdo', 'Pavé tactile, côté gauche',
                                'Touchpad, linke Seite', 'Touchpad, lato sinistro', 'Touchpad, lewa strona',
                                'Сенсорная панель, слева', 'タッチパッド左'),
    'Touchpad, lado direito': ('Touchpad, right side', 'Panel táctil, lado derecho', 'Pavé tactile, côté droit',
                               'Touchpad, rechte Seite', 'Touchpad, lato destro', 'Touchpad, prawa strona',
                               'Сенсорная панель, справа', 'タッチパッド右'),
    'Agitar o controle (lanterna)': ('Shake the controller (flashlight)', 'Agitar el mando (linterna)',
                                     'Secouer la manette (lampe)', 'Controller schütteln (Taschenlampe)',
                                     'Scuoti il controller (torcia)', 'Potrząśnij padem (latarka)',
                                     'Встряхнуть геймпад (фонарик)', 'コントローラーを振る (ライト)'),
    'Cima': ('Up', 'Arriba', 'Haut', 'Oben', 'Su', 'Góra', 'Вверх', '上'),
    'Baixo': ('Down', 'Abajo', 'Bas', 'Unten', 'Giù', 'Dół', 'Вниз', '下'),
    'Esquerda': ('Left', 'Izquierda', 'Gauche', 'Links', 'Sinistra', 'Lewo', 'Влево', '左'),
    'Direita': ('Right', 'Derecha', 'Droite', 'Rechts', 'Destra', 'Prawo', 'Вправо', '右'),
    'Usar o mouse': ('Use the mouse', 'Usar el ratón', 'Utiliser la souris', 'Maus verwenden', 'Usa il mouse',
                     'Używaj myszy', 'Использовать мышь', 'マウスを使う'),
    'Sensibilidade do mouse': ('Mouse sensitivity', 'Sensibilidad del ratón', 'Sensibilité de la souris',
                               'Mausempfindlichkeit', 'Sensibilità del mouse', 'Czułość myszy',
                               'Чувствительность мыши', 'マウス感度'),
    'Sensibilidade ao mirar': ('Aim sensitivity', 'Sensibilidad al apuntar', 'Sensibilité en visée',
                               'Empfindlichkeit beim Zielen', 'Sensibilità in mira', 'Czułość podczas celowania',
                               'Чувствительность при прицеливании', 'エイム時の感度'),
    'Sensibilidade própria com luneta': ('Separate scope sensitivity', 'Sensibilidad propia con mira telescópica',
                                         'Sensibilité de lunette séparée', 'Eigene Zielfernrohr-Empfindlichkeit',
                                         'Sensibilità mirino separata', 'Osobna czułość z lunetą',
                                         'Отдельная чувствительность с прицелом', 'スコープ専用の感度'),
    'Desligada: a luneta usa a mesma sensibilidade de quando se mira.': (
        'Off: scopes use the same sensitivity as aiming.', 'Desactivada: la mira telescópica usa la misma sensibilidad que al apuntar.',
        'Désactivée : la lunette utilise la même sensibilité que la visée.',
        'Aus: Zielfernrohre nutzen dieselbe Empfindlichkeit wie beim Zielen.',
        'Disattivata: il mirino usa la stessa sensibilità della mira.',
        'Wyłączona: luneta używa tej samej czułości co celowanie.',
        'Выключено: прицел использует ту же чувствительность, что и прицеливание.',
        'オフ：スコープはエイム時と同じ感度を使います。'),
    'Sensibilidade com luneta': ('Scope sensitivity', 'Sensibilidad con mira telescópica', 'Sensibilité avec lunette',
                                 'Empfindlichkeit mit Zielfernrohr', 'Sensibilità con mirino', 'Czułość z lunetą',
                                 'Чувствительность с прицелом', 'スコープ時の感度'),
    'Inverter eixo vertical': ('Invert vertical axis', 'Invertir eje vertical', "Inverser l'axe vertical",
                               'Vertikale Achse umkehren', 'Inverti asse verticale', 'Odwróć oś pionową',
                               'Инвертировать вертикальную ось', '上下を反転'),
    'Inverter eixo horizontal': ('Invert horizontal axis', 'Invertir eje horizontal', "Inverser l'axe horizontal",
                                 'Horizontale Achse umkehren', 'Inverti asse orizzontale', 'Odwróć oś poziomą',
                                 'Инвертировать горизонтальную ось', '左右を反転'),
    'Direção antiga de pallets e lixeiras': (
        'Old pallet and dumpster steering', 'Dirección antigua de palés y contenedores',
        'Ancienne direction des palettes et bennes', 'Alte Steuerung für Paletten und Container',
        'Vecchio controllo di pallet e cassonetti', 'Stare sterowanie paletami i kontenerami',
        'Старое управление поддонами и мусорными баками', '旧式のパレット・ゴミ箱操作'),
    'Ligada: ao empurrar, o mouse vira o objeto e a câmera o segue (como antes). Desligada: a câmera fica livre e o objeto vira para onde ela olha, como no Part I.': (
        'On: while pushing, the mouse turns the object and the camera follows it (as before). Off: the camera '
        'stays free and the object turns where it looks, as in Part I.',
        'Activada: al empujar, el ratón gira el objeto y la cámara lo sigue (como antes). Desactivada: la cámara '
        'queda libre y el objeto gira hacia donde mira, como en Part I.',
        "Activée : en poussant, la souris tourne l'objet et la caméra le suit (comme avant). Désactivée : la "
        "caméra reste libre et l'objet tourne vers où elle regarde, comme dans Part I.",
        'An: Beim Schieben dreht die Maus das Objekt und die Kamera folgt ihm (wie bisher). Aus: Die Kamera '
        'bleibt frei und das Objekt dreht sich dorthin, wohin sie schaut, wie in Part I.',
        "Attivo: spingendo, il mouse gira l'oggetto e la telecamera lo segue (come prima). Disattivo: la "
        "telecamera resta libera e l'oggetto gira dove guarda, come in Part I.",
        'Włączone: podczas pchania mysz obraca obiekt, a kamera za nim podąża (jak dawniej). Wyłączone: kamera '
        'pozostaje swobodna, a obiekt obraca się tam, gdzie patrzy, jak w Part I.',
        'Вкл.: при толкании мышь поворачивает объект, а камера следует за ним (как раньше). Выкл.: камера '
        'свободна, а объект поворачивается туда, куда она смотрит, как в Part I.',
        'オン: 押している間、マウスで物を回し、カメラが追従します(従来どおり)。オフ: カメラは自由に動き、'
        'Part I のように物がカメラの向きへ回ります。'),
    'Espaço': ('Space', 'Espacio', 'Espace', 'Leertaste', 'Spazio', 'Spacja', 'Пробел', 'スペース'),
    'Ctrl esquerdo': ('Left Ctrl', 'Ctrl izquierdo', 'Ctrl gauche', 'Strg links', 'Ctrl sinistro', 'Lewy Ctrl',
                      'Левый Ctrl', '左Ctrl'),
    'Ctrl direito': ('Right Ctrl', 'Ctrl derecho', 'Ctrl droit', 'Strg rechts', 'Ctrl destro', 'Prawy Ctrl',
                     'Правый Ctrl', '右Ctrl'),
    'Shift esquerdo': ('Left Shift', 'Mayús izquierda', 'Maj gauche', 'Umschalt links', 'Maiusc sinistro',
                       'Lewy Shift', 'Левый Shift', '左Shift'),
    'Shift direito': ('Right Shift', 'Mayús derecha', 'Maj droite', 'Umschalt rechts', 'Maiusc destro', 'Prawy Shift',
                      'Правый Shift', '右Shift'),
    'Alt esquerdo': ('Left Alt', 'Alt izquierdo', 'Alt gauche', 'Alt links', 'Alt sinistro', 'Lewy Alt', 'Левый Alt',
                     '左Alt'),
    'Alt direito': ('Right Alt', 'Alt derecho', 'Alt droit', 'Alt rechts', 'Alt destro', 'Prawy Alt', 'Правый Alt',
                    '右Alt'),
    'Botão esquerdo do mouse': ('Left mouse button', 'Botón izquierdo del ratón', 'Bouton gauche de la souris',
                                'Linke Maustaste', 'Tasto sinistro del mouse', 'Lewy przycisk myszy',
                                'Левая кнопка мыши', 'マウス左ボタン'),
    'Botão direito do mouse': ('Right mouse button', 'Botón derecho del ratón', 'Bouton droit de la souris',
                               'Rechte Maustaste', 'Tasto destro del mouse', 'Prawy przycisk myszy',
                               'Правая кнопка мыши', 'マウス右ボタン'),
    'Botão do meio do mouse': ('Middle mouse button', 'Botón central del ratón', 'Bouton du milieu de la souris',
                               'Mittlere Maustaste', 'Tasto centrale del mouse', 'Środkowy przycisk myszy',
                               'Средняя кнопка мыши', 'マウス中ボタン'),
    'Botão lateral 1 do mouse': ('Mouse side button 1', 'Botón lateral 1 del ratón', 'Bouton latéral 1 de la souris',
                                 'Maus-Seitentaste 1', 'Tasto laterale 1 del mouse', 'Boczny przycisk myszy 1',
                                 'Боковая кнопка мыши 1', 'マウスサイドボタン1'),
    'Botão lateral 2 do mouse': ('Mouse side button 2', 'Botón lateral 2 del ratón', 'Bouton latéral 2 de la souris',
                                 'Maus-Seitentaste 2', 'Tasto laterale 2 del mouse', 'Boczny przycisk myszy 2',
                                 'Боковая кнопка мыши 2', 'マウスサイドボタン2'),
    'Roda do mouse para cima': ('Mouse wheel up', 'Rueda del ratón arriba', 'Molette vers le haut', 'Mausrad hoch',
                                'Rotella su', 'Kółko myszy w górę', 'Колесо мыши вверх', 'ホイール上'),
    'Roda do mouse para baixo': ('Mouse wheel down', 'Rueda del ratón abajo', 'Molette vers le bas', 'Mausrad runter',
                                 'Rotella giù', 'Kółko myszy w dół', 'Колесо мыши вниз', 'ホイール下'),
    'Controle': ('Controller', 'Mando', 'Manette', 'Controller', 'Controller', 'Pad', 'Геймпад', 'コントローラー'),
    'Mexa no controle ou aperte as teclas e os botões do mouse configurados: o desenho mostra cada comando.': (
        'Move the controller or press the bound keys and mouse buttons: the drawing shows each input.',
        'Mueve el mando o pulsa las teclas y botones del ratón asignados: el dibujo muestra cada entrada.',
        'Bougez la manette ou appuyez sur les touches et boutons de souris assignés : le dessin montre chaque commande.',
        'Bewege den Controller oder drücke die belegten Tasten und Maustasten: die Zeichnung zeigt jede Eingabe.',
        'Muovi il controller o premi i tasti e i pulsanti del mouse assegnati: il disegno mostra ogni comando.',
        'Porusz padem lub naciśnij przypisane klawisze i przyciski myszy: rysunek pokazuje każde wejście.',
        'Подвигайте геймпад или нажмите назначенные клавиши и кнопки мыши: рисунок показывает каждое нажатие.',
        'コントローラーを動かすか、割り当てたキーやマウスボタンを押すと、図に入力が表示されます。'),
    'Controle conectado: {}': ('Controller connected: {}', 'Mando conectado: {}', 'Manette connectée : {}',
                               'Controller verbunden: {}', 'Controller collegato: {}', 'Pad podłączony: {}',
                               'Геймпад подключён: {}', 'コントローラー接続中: {}'),
    'Nenhum controle conectado.': ('No controller connected.', 'Ningún mando conectado.', 'Aucune manette connectée.',
                                   'Kein Controller verbunden.', 'Nessun controller collegato.',
                                   'Brak podłączonego pada.', 'Геймпад не подключён.',
                                   'コントローラーが接続されていません。'),
    'Leitura do controle indisponível (SDL3.dll não encontrado).': (
        'Controller reading unavailable (SDL3.dll not found).',
        'Lectura del mando no disponible (no se encontró SDL3.dll).',
        'Lecture de la manette indisponible (SDL3.dll introuvable).',
        'Controller kann nicht gelesen werden (SDL3.dll nicht gefunden).',
        'Lettura del controller non disponibile (SDL3.dll non trovato).',
        'Odczyt pada niedostępny (nie znaleziono SDL3.dll).',
        'Чтение геймпада недоступно (SDL3.dll не найден).',
        'コントローラーを読み取れません (SDL3.dll が見つかりません)。'),
    'Leitura do controle indisponível (biblioteca SDL3 não encontrada).': (
        'Controller reading unavailable (the SDL3 library was not found).',
        'Lectura del mando no disponible (no se encontró la biblioteca SDL3).',
        'Lecture de la manette indisponible (bibliothèque SDL3 introuvable).',
        'Controller kann nicht gelesen werden (SDL3-Bibliothek nicht gefunden).',
        'Lettura del controller non disponibile (libreria SDL3 non trovata).',
        'Odczyt pada niedostępny (nie znaleziono biblioteki SDL3).',
        'Чтение геймпада недоступно (библиотека SDL3 не найдена).',
        'コントローラーを読み取れません (SDL3 ライブラリが見つかりません)。'),
    'Vibração do controle': ('Controller vibration', 'Vibración del mando', 'Vibration de la manette',
                             'Controller-Vibration', 'Vibrazione del controller', 'Wibracje pada',
                             'Вибрация геймпада', 'コントローラーの振動'),
    'Vibração': ('Vibration', 'Vibración', 'Vibration', 'Vibration', 'Vibrazione', 'Wibracje', 'Вибрация', '振動'),
    'Testar vibração': ('Test vibration', 'Probar vibración', 'Tester la vibration', 'Vibration testen',
                        'Prova vibrazione', 'Testuj wibracje', 'Проверить вибрацию', '振動をテスト'),
    'Mira': ('Aiming', 'Puntería', 'Visée', 'Zielen', 'Mira', 'Celowanie', 'Прицеливание', '照準'),
    'Assistência de mira': ('Aim assist', 'Asistencia de apuntado', 'Aide à la visée', 'Zielhilfe',
                            'Assistenza alla mira', 'Wspomaganie celowania', 'Помощь в прицеливании',
                            'エイムアシスト'),
    'Desligada: o jogo não ajuda a mira a seguir os inimigos. Vale na próxima vez que o jogo abrir.': (
        'Off: the game does not help the crosshair follow enemies. Applies the next time the game starts.',
        'Desactivada: el juego no ayuda a la mira a seguir a los enemigos. Se aplica la próxima vez que se abra '
        'el juego.',
        "Désactivée : le jeu n'aide pas le réticule à suivre les ennemis. S'applique au prochain lancement du jeu.",
        'Aus: Das Spiel hilft dem Fadenkreuz nicht, Gegnern zu folgen. Gilt ab dem nächsten Spielstart.',
        'Disattivata: il gioco non aiuta il mirino a seguire i nemici. Vale dal prossimo avvio del gioco.',
        'Wyłączone: gra nie pomaga celownikowi podążać za wrogami. Działa od następnego uruchomienia gry.',
        'Выкл.: игра не помогает прицелу следовать за врагами. Действует со следующего запуска игры.',
        'オフ: 照準が敵を追うのをゲームが補助しません。次回のゲーム起動時から有効です。'),
    'Lanterna': ('Flashlight', 'Linterna', 'Lampe torche', 'Taschenlampe', 'Torcia', 'Latarka', 'Фонарик',
                 '懐中電灯'),
    'Lanterna nunca falha': ('Flashlight never flickers', 'La linterna nunca falla', 'La lampe ne faiblit jamais',
                             'Taschenlampe flackert nie', 'La torcia non si guasta mai', 'Latarka nigdy nie migocze',
                             'Фонарик никогда не мигает', '懐中電灯がちらつかない'),
    'Ligada: a lanterna não pisca nem apaga, sem precisar agitar o controle. Vale na próxima vez que o jogo abrir.': (
        'On: the flashlight does not flicker or go out, with no need to shake the controller. Applies the next time '
        'the game starts.',
        'Activada: la linterna no parpadea ni se apaga, sin necesidad de agitar el mando. Se aplica la próxima vez '
        'que se abra el juego.',
        "Activée : la lampe ne clignote pas et ne s'éteint pas, sans secouer la manette. S'applique au prochain "
        "lancement du jeu.",
        'An: Die Taschenlampe flackert nicht und geht nicht aus, ohne den Controller zu schütteln. Gilt ab dem '
        'nächsten Spielstart.',
        'Attiva: la torcia non sfarfalla né si spegne, senza dover scuotere il controller. Vale dal prossimo avvio '
        'del gioco.',
        'Włączone: latarka nie migocze ani nie gaśnie, bez potrząsania padem. Działa od następnego uruchomienia gry.',
        'Вкл.: фонарик не мигает и не гаснет, трясти геймпад не нужно. Действует со следующего запуска игры.',
        'オン: コントローラーを振らなくても懐中電灯がちらついたり消えたりしません。次回のゲーム起動時から有効です。'),
    'Controle DirectInput': ('DirectInput controller', 'Mando DirectInput', 'Manette DirectInput',
                             'DirectInput-Controller', 'Controller DirectInput', 'Pad DirectInput',
                             'Геймпад DirectInput', 'DirectInput コントローラー'),
    'Só controles não reconhecidos': ('Unrecognized controllers only', 'Solo mandos no reconocidos',
                                      'Manettes non reconnues seulement', 'Nur nicht erkannte Controller',
                                      'Solo controller non riconosciuti', 'Tylko nierozpoznane pady',
                                      'Только нераспознанные', '認識されないコントローラーのみ'),
    'Todos os controles': ('All controllers', 'Todos los mandos', 'Toutes les manettes', 'Alle Controller',
                           'Tutti i controller', 'Wszystkie pady', 'Все геймпады', 'すべてのコントローラー'),
    'Desligado': ('Off', 'Desactivado', 'Désactivé', 'Aus', 'Disattivato', 'Wyłączone', 'Выкл.', 'オフ'),
    'Remapear…': ('Remap…', 'Reasignar…', 'Réassigner…', 'Neu belegen…', 'Rimappa…', 'Zmień przypisanie…',
                  'Переназначить…', '割り当て…'),
    'Para controles que o jogo não reconhece. "Todos os controles" usa este mapeamento também nos reconhecidos '
    '(sem vibração). Vale na próxima vez que o jogo abrir.': (
        'For controllers the game does not recognize. "All controllers" uses this mapping for recognized ones too '
        '(without vibration). Applies the next time the game starts.',
        'Para mandos que el juego no reconoce. "Todos los mandos" usa esta asignación también en los reconocidos '
        '(sin vibración). Se aplica la próxima vez que se abra el juego.',
        'Pour les manettes que le jeu ne reconnaît pas. « Toutes les manettes » utilise cette assignation aussi '
        "pour les autres (sans vibration). S'applique au prochain lancement du jeu.",
        'Für Controller, die das Spiel nicht erkennt. „Alle Controller“ nutzt diese Belegung auch für erkannte '
        '(ohne Vibration). Gilt ab dem nächsten Spielstart.',
        'Per i controller che il gioco non riconosce. "Tutti i controller" usa questa mappatura anche per quelli '
        'riconosciuti (senza vibrazione). Vale dal prossimo avvio del gioco.',
        'Dla padów, których gra nie rozpoznaje. „Wszystkie pady” używa tego przypisania także dla rozpoznanych '
        '(bez wibracji). Działa od następnego uruchomienia gry.',
        'Для геймпадов, которые игра не распознаёт. «Все геймпады» применяет эту раскладку и к распознанным '
        '(без вибрации). Действует со следующего запуска игры.',
        'ゲームが認識しないコントローラー用です。「すべてのコントローラー」は認識されるものにもこの割り当てを使います '
        '(振動なし)。次回のゲーム起動時から有効です。'),
    'Remapear controle DirectInput': ('Remap DirectInput controller', 'Reasignar mando DirectInput',
                                      'Réassigner la manette DirectInput', 'DirectInput-Controller neu belegen',
                                      'Rimappa controller DirectInput', 'Przypisz pad DirectInput',
                                      'Переназначить геймпад DirectInput', 'DirectInput コントローラーの割り当て'),
    'Clique numa caixa e aperte o botão do controle, ou mova o stick. Esc cancela, Delete limpa. O direcional do '
    'controle é sempre o direcional.': (
        "Click a box and press the controller's button, or move the stick. Esc cancels, Delete clears. The "
        "controller's d-pad is always the d-pad.",
        'Haz clic en una casilla y pulsa el botón del mando, o mueve el stick. Esc cancela, Supr borra. La cruceta '
        'del mando es siempre la cruceta.',
        'Cliquez sur une case et appuyez sur le bouton de la manette, ou bougez le stick. Échap annule, Suppr '
        'efface. La croix de la manette reste la croix.',
        'Klicke auf ein Feld und drücke die Taste am Controller oder bewege den Stick. Esc bricht ab, Entf löscht. '
        'Das Steuerkreuz bleibt das Steuerkreuz.',
        'Fai clic su una casella e premi il pulsante del controller, o muovi lo stick. Esc annulla, Canc cancella. '
        'La croce direzionale resta la croce.',
        'Kliknij pole i naciśnij przycisk pada albo porusz gałką. Esc anuluje, Delete czyści. Krzyżak pada zawsze '
        'jest krzyżakiem.',
        'Нажмите на поле и нажмите кнопку геймпада или сдвиньте стик. Esc — отмена, Delete — очистить. '
        'Крестовина геймпада всегда остаётся крестовиной.',
        '枠をクリックしてコントローラーのボタンを押すか、スティックを動かします。Escで取り消し、Deleteで消去。'
        '方向パッドは常に方向パッドです。'),
    'Aperte um botão…': ('Press a button…', 'Pulsa un botón…', 'Appuyez sur un bouton…', 'Taste drücken…',
                         'Premi un pulsante…', 'Naciśnij przycisk…', 'Нажмите кнопку…', 'ボタンを押して…'),
    'Mova o stick…': ('Move the stick…', 'Mueve el stick…', 'Bougez le stick…', 'Stick bewegen…',
                      'Muovi lo stick…', 'Porusz gałką…', 'Сдвиньте стик…', 'スティックを動かして…'),
    'Botão {}': ('Button {}', 'Botón {}', 'Bouton {}', 'Taste {}', 'Pulsante {}', 'Przycisk {}', 'Кнопка {}',
                 'ボタン {}'),
    'Eixo {}': ('Axis {}', 'Eje {}', 'Axe {}', 'Achse {}', 'Asse {}', 'Oś {}', 'Ось {}', '軸 {}'),
    'Sticks': ('Sticks', 'Sticks', 'Sticks', 'Sticks', 'Stick', 'Gałki', 'Стики', 'スティック'),
    'Direcional (hat)': ('D-pad (hat)', 'Cruceta (hat)', 'Croix (hat)', 'Steuerkreuz (Hat)', 'Croce (hat)',
                         'Krzyżak (hat)', 'Крестовина (hat)', '方向パッド (ハット)'),
    'Sensor de movimento funcionando: agitar o controle já conserta a lanterna no jogo, sem mapear nada (menos '
    'com "Todos os controles").': (
        'Motion sensor working: shaking the controller already fixes the flashlight in the game, with nothing to '
        'map (except with "All controllers").',
        'Sensor de movimiento funcionando: agitar el mando ya arregla la linterna en el juego, sin asignar nada '
        '(salvo con "Todos los mandos").',
        "Capteur de mouvement actif : secouer la manette répare déjà la lampe dans le jeu, sans rien assigner "
        "(sauf avec « Toutes les manettes »).",
        'Bewegungssensor aktiv: Schütteln repariert die Taschenlampe im Spiel schon, ohne Belegung (außer mit '
        '„Alle Controller“).',
        'Sensore di movimento attivo: scuotere il controller ripara già la torcia nel gioco, senza mappare nulla '
        '(tranne con "Tutti i controller").',
        'Czujnik ruchu działa: potrząśnięcie padem już naprawia latarkę w grze, bez przypisywania (poza '
        '„Wszystkie pady”).',
        'Датчик движения работает: встряхивание геймпада уже чинит фонарик в игре, ничего назначать не нужно '
        '(кроме режима «Все геймпады»).',
        'モーションセンサー動作中: コントローラーを振るだけでゲーム内の懐中電灯が直ります。割り当ては不要です '
        '(「すべてのコントローラー」以外)。'),
    'Aperte um botão ou mexa o eixo…': ('Press a button or move the axis…', 'Pulsa un botón o mueve el eje…',
                                        "Appuyez sur un bouton ou bougez l'axe…", 'Taste drücken oder Achse bewegen…',
                                        "Premi un pulsante o muovi l'asse…", 'Naciśnij przycisk lub porusz oś…',
                                        'Нажмите кнопку или сдвиньте ось…', 'ボタンを押すか軸を動かして…'),
    'Aperte um botão ou gatilho…': ('Press a button or trigger…', 'Pulsa un botón o gatillo…',
                                    'Appuyez sur un bouton ou une gâchette…', 'Taste oder Trigger drücken…',
                                    'Premi un pulsante o grilletto…', 'Naciśnij przycisk lub spust…',
                                    'Нажмите кнопку или курок…', 'ボタンかトリガーを押して…'),
    'Stick esquerdo, horizontal': ('Left stick, horizontal', 'Stick izquierdo, horizontal',
                                   'Stick gauche, horizontal', 'Linker Stick, horizontal',
                                   'Stick sinistro, orizzontale', 'Lewa gałka, poziomo', 'Левый стик, по горизонтали',
                                   '左スティック、横'),
    'Stick esquerdo, vertical': ('Left stick, vertical', 'Stick izquierdo, vertical', 'Stick gauche, vertical',
                                 'Linker Stick, vertikal', 'Stick sinistro, verticale', 'Lewa gałka, pionowo',
                                 'Левый стик, по вертикали', '左スティック、縦'),
    'Stick direito, horizontal': ('Right stick, horizontal', 'Stick derecho, horizontal', 'Stick droit, horizontal',
                                  'Rechter Stick, horizontal', 'Stick destro, orizzontale', 'Prawa gałka, poziomo',
                                  'Правый стик, по горизонтали', '右スティック、横'),
    'Stick direito, vertical': ('Right stick, vertical', 'Stick derecho, vertical', 'Stick droit, vertical',
                                'Rechter Stick, vertikal', 'Stick destro, verticale', 'Prawa gałka, pionowo',
                                'Правый стик, по вертикали', '右スティック、縦'),
    'Nenhum controle conectado.': ('No controller connected.', 'Ningún mando conectado.', 'Aucune manette connectée.',
                                   'Kein Controller verbunden.', 'Nessun controller collegato.',
                                   'Brak podłączonego pada.', 'Геймпад не подключён.',
                                   'コントローラーが接続されていません。'),
    'O jogo reconhece este controle: o mapeamento só vale para ele com "Todos os controles".': (
        'The game recognizes this controller: the mapping applies to it only with "All controllers".',
        'El juego reconoce este mando: la asignación solo se aplica con "Todos los mandos".',
        'Le jeu reconnaît cette manette : l\'assignation ne s\'applique qu\'avec « Toutes les manettes ».',
        'Das Spiel erkennt diesen Controller: Die Belegung gilt nur mit „Alle Controller“.',
        'Il gioco riconosce questo controller: la mappatura vale solo con "Tutti i controller".',
        'Gra rozpoznaje ten pad: przypisanie działa tylko z „Wszystkie pady”.',
        'Игра распознаёт этот геймпад: раскладка действует только с «Все геймпады».',
        'このコントローラーはゲームが認識します: 割り当ては「すべてのコントローラー」の時のみ有効です。'),
    'eixos': ('axes', 'ejes', 'axes', 'Achsen', 'assi', 'osie', 'осей', '軸'),
    'botões': ('buttons', 'botones', 'boutons', 'Tasten', 'pulsanti', 'przyciski', 'кнопок', 'ボタン'),
    'Apertados agora: {}': ('Pressed now: {}', 'Pulsados ahora: {}', 'Appuyés : {}', 'Gerade gedrückt: {}',
                            'Premuti ora: {}', 'Wciśnięte teraz: {}', 'Нажаты сейчас: {}', '押されているボタン: {}'),
    'Ícones dos botões': ('Button icons', 'Iconos de los botones', 'Icônes des boutons', 'Tastensymbole',
                          'Icone dei pulsanti', 'Ikony przycisków', 'Значки кнопок', 'ボタンアイコン'),
    'Automático': ('Automatic', 'Automático', 'Automatique', 'Automatisch', 'Automatico', 'Automatycznie',
                   'Автоматически', '自動'),
    'Do controle conectado': ('Connected controller', 'Del mando conectado', 'De la manette connectée',
                              'Vom verbundenen Controller', 'Del controller collegato', 'Podłączonego pada',
                              'Подключённого геймпада', '接続中のコントローラー'),
    'Automático troca entre teclado e controle conforme o que você usa. "Do controle conectado" segue o tipo '
    'do controle (letras da Nintendo, por exemplo). Vale na próxima vez que o jogo abrir.': (
        'Automatic switches between keyboard and controller as you play. "Connected controller" follows the '
        "controller's type (Nintendo letters, for example). Applies the next time the game starts.",
        'Automático cambia entre teclado y mando según lo que uses. "Del mando conectado" sigue el tipo de mando '
        '(letras de Nintendo, por ejemplo). Se aplica la próxima vez que se abra el juego.',
        'Automatique passe du clavier à la manette selon ce que vous utilisez. « De la manette connectée » suit '
        'le type de manette (lettres Nintendo, par exemple). S’applique au prochain lancement du jeu.',
        'Automatisch wechselt je nach Eingabe zwischen Tastatur und Controller. „Vom verbundenen Controller“ '
        'folgt dessen Typ (z. B. Nintendo-Buchstaben). Gilt ab dem nächsten Spielstart.',
        'Automatico passa da tastiera a controller in base a ciò che usi. "Del controller collegato" segue il '
        'tipo di controller (lettere Nintendo, per esempio). Vale dal prossimo avvio del gioco.',
        'Automatycznie przełącza między klawiaturą a padem zależnie od tego, czego używasz. „Podłączonego pada” '
        'zależy od typu pada (np. litery Nintendo). Działa od następnego uruchomienia gry.',
        'Автоматически переключается между клавиатурой и геймпадом по тому, что вы используете. «Подключённого '
        'геймпада» следует его типу (например, буквы Nintendo). Применяется при следующем запуске игры.',
        '自動は使っている入力に合わせてキーボードとコントローラーを切り替えます。「接続中のコントローラー」は'
        'コントローラーの種類に従います (例: Nintendo の文字)。次回のゲーム起動時から有効です。'),
}

# The art is the player's own dump's (sce_sys), read at run time: no game file in the repository.
ART = ["sce_sys/pic1.png", "sce_sys/pic0.png"]
# Folders the player can change; empty is the default. {key: (text key, default)}.
FOLDERS = {"game": ("game_folder", GAME), "saves": ("saves_folder", USER), "cache": ("cache_folder", USER / "cache")}
# The update is the one next to the game folder (tools/probe_tlou.py find_update).
UI_LANGUAGES = {"pt": "Português", "en": "English", "es": "Español", "fr": "Français", "de": "Deutsch",
                "it": "Italiano", "pl": "Polski", "ru": "Русский", "ja": "日本語"}
KEYS = ("subtitle video game language ui_language display resolution fps upscaler quality vsync show_fps "
        "motion_blur job_sleep profile play running starting ready debug log no_game no_exe borderless fullscreen "
        "windowed off q_native q_quality q_balanced q_performance q_ultra warn tab_live tab_startup note_live "
        "note_startup reset folders game_folder saves_folder cache_folder browse default_folder folders_note "
        "no_eboot background_shaders controls pro_shadows").split()
TEXT_TABLE = {
    "pt": ["Port para PC", "Vídeo", "Jogo", "Idioma", "Idioma do launcher", "Modo de tela", "Resolução",
           "Limite de FPS", "Upscaler", "Qualidade do upscaler", "VSync", "Mostrar FPS no jogo", "Motion blur",
           "Reduzir uso de CPU ocioso", "Gravar perfil de desempenho (cerca de 10% menos FPS)", "JOGAR", "EM EXECUÇÃO",
           "INICIANDO...", "Pronto", "Debug", "Abrir log", "Jogo não encontrado em {}",
           "Executável não encontrado: rode gow3_pc/build.sh", "Sem borda", "Tela cheia", "Janela", "Desligado", "Nativo",
           "Qualidade", "Equilibrado", "Desempenho", "Ultra desempenho",
           "Para diagnóstico. Algumas opções podem travar o jogo ou causar bugs gráficos.", "Ao vivo", "Ao iniciar",
           "Valem na hora, com o jogo aberto, e duram só esta execução.", "Valem a partir da próxima vez que o jogo abrir.",
           "Restaurar padrão",
           "Pastas",
           "Arquivos do jogo",
           "Saves",
           "Cache de shaders",
           "Procurar",
           "Padrão",
           "A atualização é procurada ao lado da pasta do jogo, com '-patch' no nome. Mudar a pasta de saves ou de cache não move os arquivos: o jogo começa sem saves, ou recompila os shaders.",
           "Esta pasta não tem eboot.bin",
           "Compilar shaders em segundo plano", "Controles", "Sombras do PS4 Pro (maior resolução)"],
    "en": ["PC port", "Video", "Game", "Language", "Launcher language", "Display mode", "Resolution",
           "FPS limit", "Upscaler", "Upscaler quality", "VSync", "Show FPS in game", "Motion blur",
           "Reduce idle CPU use", "Record a performance profile (about 10% fewer FPS)", "PLAY", "RUNNING", "STARTING...",
           "Ready", "Debug", "Open log", "Game not found in {}", "Executable not found: run gow3_pc/build.sh", "Borderless",
           "Fullscreen", "Windowed", "Off", "Native", "Quality", "Balanced", "Performance", "Ultra performance",
           "For diagnostics. Some options may hang the game or cause graphics bugs.", "Live", "At start",
           "Apply at once, with the game open, for this run only.", "Apply the next time the game opens.",
           "Restore defaults",
           "Folders",
           "Game files",
           "Saves",
           "Shader cache",
           "Browse",
           "Default",
           "The update is looked for beside the game folder, with '-patch' in its name. Changing the saves or cache folder does not move the files: the game starts with no saves, or compiles its shaders again.",
           "This folder has no eboot.bin",
           "Compile shaders in the background", "Controls", "PS4 Pro shadows (higher resolution)"],
    "es": ["Port para PC", "Vídeo", "Juego", "Idioma", "Idioma del launcher", "Modo de pantalla",
           "Resolución", "Límite de FPS", "Upscaler", "Calidad del upscaler", "VSync", "Mostrar FPS en el juego",
           "Desenfoque de movimiento", "Reducir el uso de CPU inactiva",
           "Grabar perfil de rendimiento (cerca de 10% menos FPS)", "JUGAR", "EN EJECUCIÓN", "INICIANDO...", "Listo", "Debug",
           "Abrir registro", "Juego no encontrado en {}", "Ejecutable no encontrado: ejecuta gow3_pc/build.sh", "Sin bordes",
           "Pantalla completa", "Ventana", "Desactivado", "Nativo", "Calidad", "Equilibrado", "Rendimiento",
           "Ultra rendimiento", "Para diagnóstico. Algunas opciones pueden bloquear el juego o causar errores gráficos.",
           "En vivo", "Al iniciar", "Se aplican al momento, con el juego abierto, solo en esta ejecución.",
           "Se aplican la próxima vez que se abra el juego.", "Restaurar valores",
           "Carpetas",
           "Archivos del juego",
           "Partidas guardadas",
           "Caché de shaders",
           "Examinar",
           "Predeterminada",
           "La actualización se busca junto a la carpeta del juego, con '-patch' en el nombre. Cambiar la carpeta de partidas o de caché no mueve los archivos: el juego empieza sin partidas o vuelve a compilar los shaders.",
           "Esta carpeta no tiene eboot.bin",
           "Compilar shaders en segundo plano", "Controles", "Sombras de PS4 Pro (mayor resolución)"],
    "fr": ["Portage PC", "Vidéo", "Jeu", "Langue", "Langue du launcher", "Mode d'affichage", "Résolution",
           "Limite d'IPS", "Upscaler", "Qualité de l'upscaler", "VSync", "Afficher les IPS en jeu", "Flou de mouvement",
           "Réduire l'usage du CPU au repos", "Enregistrer un profil de performance (environ 10 % d'IPS en moins)", "JOUER",
           "EN COURS", "DÉMARRAGE...", "Prêt", "Debug", "Ouvrir le journal", "Jeu introuvable dans {}",
           "Exécutable introuvable : lancez gow3_pc/build.sh", "Sans bordure", "Plein écran", "Fenêtré", "Désactivé", "Natif",
           "Qualité", "Équilibré", "Performance", "Ultra performance",
           "Pour le diagnostic. Certaines options peuvent bloquer le jeu ou causer des bugs graphiques.", "En direct",
           "Au démarrage", "S'appliquent tout de suite, jeu ouvert, pour cette session seulement.",
           "S'appliquent à la prochaine ouverture du jeu.", "Rétablir les valeurs",
           "Dossiers",
           "Fichiers du jeu",
           "Sauvegardes",
           "Cache des shaders",
           "Parcourir",
           "Par défaut",
           "La mise à jour est cherchée à côté du dossier du jeu, avec '-patch' dans son nom. Changer le dossier des sauvegardes ou du cache ne déplace pas les fichiers : le jeu démarre sans sauvegardes ou recompile ses shaders.",
           "Ce dossier ne contient pas eboot.bin",
           "Compiler les shaders en arrière-plan", "Commandes", "Ombres de la PS4 Pro (meilleure résolution)"],
    "de": ["PC-Port", "Video", "Spiel", "Sprache", "Launcher-Sprache", "Anzeigemodus", "Auflösung", "FPS-Limit",
           "Upscaler", "Upscaler-Qualität", "VSync", "FPS im Spiel anzeigen", "Bewegungsunschärfe",
           "CPU-Last im Leerlauf senken", "Leistungsprofil aufzeichnen (etwa 10 % weniger FPS)", "SPIELEN", "LÄUFT",
           "STARTET...", "Bereit", "Debug", "Log öffnen", "Spiel nicht gefunden in {}",
           "Programmdatei nicht gefunden: gow3_pc/build.sh ausführen", "Randlos", "Vollbild", "Fenster", "Aus", "Nativ",
           "Qualität", "Ausgewogen", "Leistung", "Ultra-Leistung",
           "Zur Diagnose. Manche Optionen können das Spiel einfrieren oder Grafikfehler verursachen.", "Live", "Beim Start",
           "Gelten sofort bei laufendem Spiel, nur für diesen Start.", "Gelten beim nächsten Spielstart.",
           "Standard wiederherstellen",
           "Ordner",
           "Spieldateien",
           "Spielstände",
           "Shader-Cache",
           "Durchsuchen",
           "Standard",
           "Das Update wird neben dem Spielordner gesucht, mit '-patch' im Namen. Ein anderer Ordner für Spielstände oder Cache verschiebt die Dateien nicht: Das Spiel startet ohne Spielstände oder kompiliert die Shader neu.",
           "Dieser Ordner enthält keine eboot.bin",
           "Shader im Hintergrund kompilieren", "Steuerung", "PS4-Pro-Schatten (höhere Auflösung)"],
    "it": ["Port per PC", "Video", "Gioco", "Lingua", "Lingua del launcher", "Modalità schermo",
           "Risoluzione", "Limite FPS", "Upscaler", "Qualità dell'upscaler", "VSync", "Mostra FPS in gioco",
           "Sfocatura di movimento", "Riduci l'uso della CPU inattiva",
           "Registra profilo prestazioni (circa 10% di FPS in meno)", "GIOCA", "IN ESECUZIONE", "AVVIO...", "Pronto", "Debug",
           "Apri log", "Gioco non trovato in {}", "Eseguibile non trovato: esegui gow3_pc/build.sh", "Senza bordi",
           "Schermo intero", "Finestra", "Disattivato", "Nativo", "Qualità", "Bilanciato", "Prestazioni", "Ultra prestazioni",
           "Per la diagnostica. Alcune opzioni possono bloccare il gioco o causare errori grafici.", "Dal vivo", "All'avvio",
           "Valgono subito, a gioco aperto, solo per questa esecuzione.", "Valgono al prossimo avvio del gioco.",
           "Ripristina predefiniti",
           "Cartelle",
           "File del gioco",
           "Salvataggi",
           "Cache degli shader",
           "Sfoglia",
           "Predefinita",
           "L'aggiornamento viene cercato accanto alla cartella del gioco, con '-patch' nel nome. Cambiare la cartella dei salvataggi o della cache non sposta i file: il gioco parte senza salvataggi o ricompila gli shader.",
           "Questa cartella non contiene eboot.bin",
           "Compila gli shader in background", "Comandi", "Ombre di PS4 Pro (risoluzione più alta)"],
    "pl": ["Port na PC", "Obraz", "Gra", "Język", "Język launchera", "Tryb ekranu", "Rozdzielczość", "Limit FPS",
           "Upscaler", "Jakość upscalera", "VSync", "Pokazuj FPS w grze", "Rozmycie ruchu", "Mniejsze użycie CPU w bezczynności",
           "Nagrywaj profil wydajności (około 10% mniej FPS)", "GRAJ", "URUCHOMIONO", "URUCHAMIANIE...", "Gotowe", "Debug",
           "Otwórz log", "Nie znaleziono gry w {}", "Nie znaleziono pliku wykonywalnego: uruchom gow3_pc/build.sh",
           "Bez ramek", "Pełny ekran", "Okno", "Wyłączone", "Natywna", "Jakość", "Zrównoważona", "Wydajność", "Ultra wydajność",
           "Do diagnostyki. Niektóre opcje mogą zawiesić grę lub powodować błędy grafiki.", "Na żywo", "Przy starcie",
           "Działają od razu, przy otwartej grze, tylko w tym uruchomieniu.", "Działają od następnego uruchomienia gry.",
           "Przywróć domyślne",
           "Foldery",
           "Pliki gry",
           "Zapisy",
           "Pamięć podręczna shaderów",
           "Przeglądaj",
           "Domyślny",
           "Aktualizacja jest szukana obok folderu gry, z '-patch' w nazwie. Zmiana folderu zapisów lub pamięci podręcznej nie przenosi plików: gra zacznie bez zapisów albo ponownie skompiluje shadery.",
           "Ten folder nie zawiera eboot.bin",
           "Kompiluj shadery w tle", "Sterowanie", "Cienie z PS4 Pro (wyższa rozdzielczość)"],
    "ru": ["Порт для ПК", "Видео", "Игра", "Язык", "Язык лаунчера", "Режим экрана", "Разрешение", "Лимит FPS",
           "Апскейлер", "Качество апскейлера", "VSync", "Показывать FPS в игре", "Размытие в движении",
           "Снизить нагрузку на ЦП в простое", "Записывать профиль производительности (примерно на 10% меньше FPS)", "ИГРАТЬ",
           "ЗАПУЩЕНО", "ЗАПУСК...", "Готово", "Отладка", "Открыть журнал", "Игра не найдена в {}",
           "Исполняемый файл не найден: запустите gow3_pc/build.sh", "Без рамки", "Полный экран", "В окне", "Выключено",
           "Родное", "Качество", "Баланс", "Производительность", "Ультрапроизводительность",
           "Для диагностики. Некоторые параметры могут привести к зависанию или графическим ошибкам.", "На лету", "При запуске",
           "Применяются сразу, при открытой игре, только на этот запуск.", "Применяются при следующем запуске игры.",
           "Восстановить значения",
           "Папки",
           "Файлы игры",
           "Сохранения",
           "Кэш шейдеров",
           "Обзор",
           "По умолчанию",
           "Обновление ищется рядом с папкой игры, с '-patch' в имени. Смена папки сохранений или кэша не переносит файлы: игра начнётся без сохранений или заново скомпилирует шейдеры.",
           "В этой папке нет eboot.bin",
           "Компилировать шейдеры в фоне", "Управление", "Тени PS4 Pro (более высокое разрешение)"],
    "ja": ["PC移植版", "映像", "ゲーム", "言語", "ランチャーの言語", "表示モード", "解像度", "FPS上限", "アップスケーラー",
           "アップスケーラーの品質", "VSync", "ゲーム内にFPSを表示", "モーションブラー", "待機時のCPU使用を減らす",
           "パフォーマンスプロファイルを記録(FPSが約10%低下)", "プレイ", "実行中", "起動中...", "準備完了", "デバッグ", "ログを開く",
           "ゲームが見つかりません: {}", "実行ファイルが見つかりません: gow3_pc/build.sh を実行してください", "ボーダーレス", "フルスクリーン",
           "ウィンドウ", "オフ", "ネイティブ", "品質", "バランス", "パフォーマンス", "ウルトラパフォーマンス",
           "診断用です。一部のオプションはゲームの停止や表示の不具合を起こす場合があります。", "ライブ", "起動時",
           "ゲーム実行中にすぐ反映され、今回の実行のみ有効です。", "次回ゲームを開いたときに反映されます。", "初期設定に戻す",
           "フォルダー",
           "ゲームファイル",
           "セーブデータ",
           "シェーダーキャッシュ",
           "参照",
           "既定",
           "アップデートはゲームフォルダーの隣にある名前に「-patch」が付いたフォルダーから探します。セーブやキャッシュのフォルダーを変更してもファイルは移動しません。セーブなしで始まるか、シェーダーが再コンパイルされます。",
           "このフォルダーには eboot.bin がありません",
           "シェーダーをバックグラウンドでコンパイル", "操作設定", "PS4 Proの影(高解像度)"],
}
TEXTS = {code: dict(zip(KEYS, values)) for code, values in TEXT_TABLE.items()}
# The shader cache's "Clear" button (Folders window).
CLEAR_KEYS = "clear_cache clear_confirm clear_done clear_empty clear_running clear_failed".split()
CLEAR_TABLE = {
    "pt": ["Limpar", "Mover o cache de shaders para a Lixeira? O jogo compila os shaders de novo e terá pausas curtas até terminar.",
           "Cache movido para a Lixeira.", "O cache já está vazio.", "Feche o jogo antes de limpar o cache.",
           "Não foi possível mover o cache para a Lixeira."],
    "en": ["Clear", "Move the shader cache to the Recycle Bin? The game compiles its shaders again, with short pauses until it is done.",
           "Cache moved to the Recycle Bin.", "The cache is already empty.", "Close the game before clearing the cache.",
           "The cache could not be moved to the Recycle Bin."],
    "es": ["Borrar", "¿Mover la caché de shaders a la Papelera? El juego vuelve a compilar los shaders, con pausas cortas hasta terminar.",
           "Caché movida a la Papelera.", "La caché ya está vacía.", "Cierra el juego antes de borrar la caché.",
           "No se pudo mover la caché a la Papelera."],
    "fr": ["Vider", "Mettre le cache des shaders à la Corbeille ? Le jeu recompile ses shaders, avec de courtes pauses jusqu'à la fin.",
           "Cache mis à la Corbeille.", "Le cache est déjà vide.", "Fermez le jeu avant de vider le cache.",
           "Le cache n'a pas pu être mis à la Corbeille."],
    "de": ["Leeren", "Den Shader-Cache in den Papierkorb verschieben? Das Spiel kompiliert die Shader neu, mit kurzen Pausen bis es fertig ist.",
           "Cache in den Papierkorb verschoben.", "Der Cache ist bereits leer.", "Schließe das Spiel, bevor du den Cache leerst.",
           "Der Cache konnte nicht in den Papierkorb verschoben werden."],
    "it": ["Svuota", "Spostare la cache degli shader nel Cestino? Il gioco ricompila gli shader, con brevi pause finché non ha finito.",
           "Cache spostata nel Cestino.", "La cache è già vuota.", "Chiudi il gioco prima di svuotare la cache.",
           "Impossibile spostare la cache nel Cestino."],
    "pl": ["Wyczyść", "Przenieść pamięć podręczną shaderów do Kosza? Gra skompiluje shadery od nowa, z krótkimi przerwami do końca.",
           "Pamięć podręczna przeniesiona do Kosza.", "Pamięć podręczna jest już pusta.", "Zamknij grę przed czyszczeniem pamięci podręcznej.",
           "Nie udało się przenieść pamięci podręcznej do Kosza."],
    "ru": ["Очистить", "Переместить кэш шейдеров в Корзину? Игра заново скомпилирует шейдеры, с короткими паузами, пока не закончит.",
           "Кэш перемещён в Корзину.", "Кэш уже пуст.", "Закройте игру перед очисткой кэша.",
           "Не удалось переместить кэш в Корзину."],
    "ja": ["消去", "シェーダーキャッシュをごみ箱に移動しますか?ゲームはシェーダーを再コンパイルし、終わるまで短い停止が起きます。",
           "キャッシュをごみ箱に移動しました。", "キャッシュはすでに空です。", "キャッシュを消去する前にゲームを閉じてください。",
           "キャッシュをごみ箱に移動できませんでした。"],
}
for _code, _values in CLEAR_TABLE.items():
    TEXTS[_code].update(zip(CLEAR_KEYS, _values))
# The ambient shadows' size (Video section; tools/probe_tlou.py AMBIENT_SHADOWS_HALF, #66).
AMBIENT_TEXT = {
    "pt": "Sombras de contato em meia resolução (menos contorno)",
    "en": "Contact shadows at half resolution (less outline)",
    "es": "Sombras de contacto a media resolución (menos contorno)",
    "fr": "Ombres de contact en demi-résolution (moins de contour)",
    "de": "Kontaktschatten in halber Auflösung (weniger Umriss)",
    "it": "Ombre di contatto a metà risoluzione (meno contorno)",
    "pl": "Cienie kontaktowe w połowie rozdzielczości (mniej obwódek)",
    "ru": "Контактные тени в половинном разрешении (меньше ореола)",
    "ja": "接地影を半分の解像度で描画（輪郭を軽減）",
}
for _code, _value in AMBIENT_TEXT.items():
    TEXTS[_code]["ambient_half"] = _value
# The quarter-size depth those shadows are blended with: the pixel they were computed at instead of
# the farthest of each 4x4 block (GOW3_QUARTER_DEPTH, quarter_depth_pass.cpp, #5/#66).
DEPTH_TEXT = {
    "pt": "Alinhar sombras de contato com a borda dos objetos",
    "en": "Align contact shadows with object edges",
    "es": "Alinear sombras de contacto con el borde de los objetos",
    "fr": "Aligner les ombres de contact sur le bord des objets",
    "de": "Kontaktschatten an Objektkanten ausrichten",
    "it": "Allinea le ombre di contatto ai bordi degli oggetti",
    "pl": "Wyrównaj cienie kontaktowe z krawędziami obiektów",
    "ru": "Выравнивать контактные тени по краям объектов",
    "ja": "接地影を物体の輪郭に合わせる",
}
for _code, _value in DEPTH_TEXT.items():
    TEXTS[_code]["quarter_depth"] = _value
# The sun's, moon's and spotlights' volumetric light from camera rays (GOW3_VOLUMETRIC_RAYS,
# renderer_vulkan/vk_volumetric_light.h, #55).
VOLUMETRIC_TEXT = {
    "pt": "Feixes de luz sem degraus (luz volumétrica por raios)",
    "en": "Light beams without steps (ray-traced volumetric light)",
    "es": "Haces de luz sin escalones (luz volumétrica por rayos)",
    "fr": "Rayons de lumière sans paliers (lumière volumétrique par rayons)",
    "de": "Lichtstrahlen ohne Stufen (volumetrisches Licht per Strahlen)",
    "it": "Fasci di luce senza gradini (luce volumetrica a raggi)",
    "pl": "Snopy światła bez schodków (światło wolumetryczne z promieni)",
    "ru": "Лучи света без ступенек (объёмный свет по лучам)",
    "ja": "段差のない光の筋（レイによるボリュームライト）",
}
for _code, _value in VOLUMETRIC_TEXT.items():
    TEXTS[_code]["volumetric_rays"] = _value
# PR #245: shadows from fire, lanterns and workbench lamps (gow3.ini fire_shadows, also in the
# game's PC SETTINGS; src/probe.c submit_fire_point_light).
EXTRA_SHADOWS_TEXT = {
    "pt": "Sombras extras do fogo e dos lampiões",
    "en": "Extra shadows from fire and lanterns",
    "es": "Sombras extra del fuego y los faroles",
    "fr": "Ombres supplémentaires du feu et des lanternes",
    "de": "Zusätzliche Schatten von Feuer und Laternen",
    "it": "Ombre extra da fuoco e lanterne",
    "pl": "Dodatkowe cienie od ognia i lampionów",
    "ru": "Доп. тени от огня и фонарей",
    "ja": "火とランタンによる追加の影",
}
for _code, _value in EXTRA_SHADOWS_TEXT.items():
    TEXTS[_code]["extra_shadows"] = _value
# The whole-game shader list translated at a cache's first start (GOW3_SHADER_PREP,
# gow3_pc/shaders/README.md). Off by default: 3 to 10 minutes once (268 s of
# the ~310 s are the graphics driver compiling, on an i7-8750H at 2.2 GHz).
SHADER_PREP_TEXT = {
    "pt": "Preparar shaders na primeira execução (3–10 min)",
    "en": "Prepare shaders at the first start (3–10 min)",
    "es": "Preparar shaders al primer inicio (3–10 min)",
    "fr": "Préparer les shaders au premier lancement (3–10 min)",
    "de": "Shader beim ersten Start vorbereiten (3–10 Min.)",
    "it": "Prepara gli shader al primo avvio (3–10 min)",
    "pl": "Przygotuj shadery przy pierwszym uruchomieniu (3–10 min)",
    "ru": "Подготовить шейдеры при первом запуске (3–10 мин)",
    "ja": "初回起動時にシェーダーを準備する（3～10分）",
}
for _code, _value in SHADER_PREP_TEXT.items():
    TEXTS[_code]["shader_prep"] = _value
# Video memory (LOW_VRAM): the label and its three choices.
VRAM_TEXT = {
    "pt": ("Memória de vídeo", "Automático", "2-3 GB (modo econômico)", "4 GB ou mais"),
    "en": ("Video memory", "Automatic", "2-3 GB (saving mode)", "4 GB or more"),
    "es": ("Memoria de vídeo", "Automático", "2-3 GB (modo de ahorro)", "4 GB o más"),
    "fr": ("Mémoire vidéo", "Automatique", "2-3 Go (mode économe)", "4 Go ou plus"),
    "de": ("Videospeicher", "Automatisch", "2-3 GB (Sparmodus)", "4 GB oder mehr"),
    "it": ("Memoria video", "Automatico", "2-3 GB (modalità risparmio)", "4 GB o più"),
    "pl": ("Pamięć wideo", "Automatycznie", "2-3 GB (tryb oszczędny)", "4 GB lub więcej"),
    "ru": ("Видеопамять", "Автоматически", "2-3 ГБ (экономный режим)", "4 ГБ или больше"),
    "ja": ("ビデオメモリ", "自動", "2〜3 GB（節約モード）", "4 GB以上"),
}
for _code, (_label, _auto, _low, _normal) in VRAM_TEXT.items():
    TEXTS[_code].update({"vram": _label, "vram_auto": _auto, "vram_low": _low, "vram_normal": _normal})
# Anisotropic filtering (gow3.ini anisotropic_filter, also in the game's PC SETTINGS): the label and
# its Off choice (the game's own filtering); the levels are 2x-16x in every language.
ANISO_TEXT = {
    "pt": ("Filtragem anisotrópica", "Padrão do jogo"),
    "en": ("Anisotropic filtering", "Off (the game's own)"),
    "es": ("Filtrado anisotrópico", "Desactivado (del juego)"),
    "fr": ("Filtrage anisotrope", "Désactivé (celui du jeu)"),
    "de": ("Anisotrope Filterung", "Aus (Spielstandard)"),
    "it": ("Filtraggio anisotropico", "Disattivato (del gioco)"),
    "pl": ("Filtrowanie anizotropowe", "Wyłączone (gry)"),
    "ru": ("Анизотропная фильтрация", "Выкл. (как в игре)"),
    "ja": ("異方性フィルタリング", "オフ（ゲーム標準）"),
}
for _code, (_label, _off) in ANISO_TEXT.items():
    TEXTS[_code].update({"aniso": _label, "aniso_off": _off})
ANISO_LEVELS = ("2", "4", "8", "16")
# Texture quality (gow3.ini texture_quality high|low) and object detail distance (gow3.ini
# fade_distance, percent of the game's LOD distance), also in the game's PC SETTINGS: the labels,
# the two texture choices and the 100% choice (the game's own); the other percents are numbers.
QUALITY_TEXT = {
    "pt": ("Qualidade das texturas", "Alta (padrão do jogo)", "Baixa", "Distância de detalhe", "100% (padrão do jogo)"),
    "en": ("Texture quality", "High (the game's own)", "Low", "Object detail distance", "100% (the game's own)"),
    "es": ("Calidad de texturas", "Alta (del juego)", "Baja", "Distancia de detalle", "100% (del juego)"),
    "fr": ("Qualité des textures", "Élevée (celle du jeu)", "Basse", "Distance des détails", "100 % (celle du jeu)"),
    "de": ("Texturqualität", "Hoch (Spielstandard)", "Niedrig", "Detaildistanz", "100 % (Spielstandard)"),
    "it": ("Qualità texture", "Alta (del gioco)", "Bassa", "Distanza dettagli", "100% (del gioco)"),
    "pl": ("Jakość tekstur", "Wysoka (gry)", "Niska", "Zasięg szczegółów", "100% (gry)"),
    "ru": ("Качество текстур", "Высокое (как в игре)", "Низкое", "Дальность детализации", "100% (как в игре)"),
    "ja": ("テクスチャ品質", "高（ゲーム標準）", "低", "詳細表示距離", "100%（ゲーム標準）"),
}
for _code, (_label, _high, _low, _detail, _default) in QUALITY_TEXT.items():
    TEXTS[_code].update({"texture_quality": _label, "texture_high": _high, "texture_low": _low,
                         "detail_distance": _detail, "detail_default": _default})
DETAIL_DISTANCES = ("150", "200", "300", "400")
# VSync (28 Nov 2026): the Vulkan present mode, one list entry each (gow3_graphics.h VsyncOnMode,
# VsyncOffMode; vk_swapchain.cpp FindPresentMode). {entry: (vsync, ini key of that state's mode,
# mode)}; a mode the GPU lacks falls back to Mailbox (off) or FIFO (on).
VSYNC_MODES = {
    "vs_immediate": (0, "vsync_off_mode", "immediate"),
    "vs_mailbox": (0, "vsync_off_mode", "mailbox"),
    "vs_fifo": (1, "vsync_on_mode", "fifo"),
    "vs_relaxed": (1, "vsync_on_mode", "relaxed"),
    "vs_latest": (1, "vsync_on_mode", "latest_ready"),
}
# The entries' names and the (i) text, in VSYNC_MODES order.
VSYNC_TEXT = {
    "pt": (("Desligado (Immediate)", "Sem cortes (Mailbox)", "Ligado (FIFO)", "Adaptativo (FIFO Relaxed)",
            "Mais recente (FIFO Latest Ready)"),
           "Como cada quadro vai para a tela. Desligado (Immediate): na hora, com cortes na imagem (tearing), o menor atraso. "
           "Sem cortes (Mailbox): o quadro mais novo em cada atualização do monitor, sem tearing e sem esperar o monitor. "
           "Ligado (FIFO): uma fila, sem tearing; abaixo da taxa do monitor os quadros alternam entre 1 e 2 atualizações (engasgos). "
           "Adaptativo (FIFO Relaxed): como Ligado, mas um quadro atrasado aparece na hora com um corte em vez de esperar mais uma atualização. "
           "Mais recente (FIFO Latest Ready): como Ligado, mostrando sempre o quadro pronto mais novo."),
    "en": (("Off (Immediate)", "No tearing (Mailbox)", "On (FIFO)", "Adaptive (FIFO Relaxed)",
            "Newest (FIFO Latest Ready)"),
           "How each frame reaches the screen. Off (Immediate): at once, with tearing, the least delay. "
           "No tearing (Mailbox): the newest frame at each monitor refresh, no tearing and no waiting for the monitor. "
           "On (FIFO): a queue, no tearing; below the monitor's rate frames alternate between 1 and 2 refreshes (stutter). "
           "Adaptive (FIFO Relaxed): like On, but a late frame is shown at once with a tear instead of waiting one more refresh. "
           "Newest (FIFO Latest Ready): like On, always showing the newest finished frame."),
    "es": (("Desactivado (Immediate)", "Sin cortes (Mailbox)", "Activado (FIFO)", "Adaptativo (FIFO Relaxed)",
            "Más reciente (FIFO Latest Ready)"),
           "Cómo llega cada fotograma a la pantalla. Desactivado (Immediate): al instante, con cortes en la imagen (tearing), el menor retraso. "
           "Sin cortes (Mailbox): el fotograma más nuevo en cada refresco del monitor, sin tearing y sin esperar al monitor. "
           "Activado (FIFO): una cola, sin tearing; por debajo de la frecuencia del monitor los fotogramas alternan entre 1 y 2 refrescos (tirones). "
           "Adaptativo (FIFO Relaxed): como Activado, pero un fotograma tardío se muestra al instante con un corte en lugar de esperar otro refresco. "
           "Más reciente (FIFO Latest Ready): como Activado, mostrando siempre el fotograma listo más nuevo."),
    "fr": (("Désactivée (Immediate)", "Sans déchirure (Mailbox)", "Activée (FIFO)", "Adaptative (FIFO Relaxed)",
            "La plus récente (FIFO Latest Ready)"),
           "Comment chaque image arrive à l'écran. Désactivée (Immediate) : tout de suite, avec déchirure (tearing), le moins de latence. "
           "Sans déchirure (Mailbox) : l'image la plus récente à chaque rafraîchissement, sans déchirure ni attente de l'écran. "
           "Activée (FIFO) : une file, sans déchirure ; sous la fréquence de l'écran les images alternent entre 1 et 2 rafraîchissements (saccades). "
           "Adaptative (FIFO Relaxed) : comme Activée, mais une image en retard s'affiche tout de suite avec une déchirure au lieu d'attendre un rafraîchissement de plus. "
           "La plus récente (FIFO Latest Ready) : comme Activée, en montrant toujours l'image prête la plus récente."),
    "de": (("Aus (Immediate)", "Ohne Tearing (Mailbox)", "An (FIFO)", "Adaptiv (FIFO Relaxed)",
            "Neuestes (FIFO Latest Ready)"),
           "Wie jedes Bild auf den Bildschirm kommt. Aus (Immediate): sofort, mit Tearing, die geringste Verzögerung. "
           "Ohne Tearing (Mailbox): das neueste Bild bei jeder Bildwiederholung, ohne Tearing und ohne auf den Monitor zu warten. "
           "An (FIFO): eine Warteschlange, ohne Tearing; unter der Bildrate des Monitors wechseln Bilder zwischen 1 und 2 Bildwiederholungen (Ruckler). "
           "Adaptiv (FIFO Relaxed): wie An, aber ein verspätetes Bild erscheint sofort mit Tearing, statt eine weitere Bildwiederholung zu warten. "
           "Neuestes (FIFO Latest Ready): wie An, zeigt immer das neueste fertige Bild."),
    "it": (("Disattivato (Immediate)", "Senza tearing (Mailbox)", "Attivato (FIFO)", "Adattivo (FIFO Relaxed)",
            "Più recente (FIFO Latest Ready)"),
           "Come ogni fotogramma arriva sullo schermo. Disattivato (Immediate): subito, con tearing, il minor ritardo. "
           "Senza tearing (Mailbox): il fotogramma più nuovo a ogni aggiornamento del monitor, senza tearing e senza attendere il monitor. "
           "Attivato (FIFO): una coda, senza tearing; sotto la frequenza del monitor i fotogrammi alternano 1 e 2 aggiornamenti (scatti). "
           "Adattivo (FIFO Relaxed): come Attivato, ma un fotogramma in ritardo appare subito con tearing invece di attendere un altro aggiornamento. "
           "Più recente (FIFO Latest Ready): come Attivato, mostrando sempre il fotogramma pronto più nuovo."),
    "pl": (("Wyłączona (Immediate)", "Bez rozrywania (Mailbox)", "Włączona (FIFO)", "Adaptacyjna (FIFO Relaxed)",
            "Najnowsza (FIFO Latest Ready)"),
           "Jak każda klatka trafia na ekran. Wyłączona (Immediate): od razu, z rozrywaniem obrazu (tearing), najmniejsze opóźnienie. "
           "Bez rozrywania (Mailbox): najnowsza klatka przy każdym odświeżeniu monitora, bez rozrywania i bez czekania na monitor. "
           "Włączona (FIFO): kolejka, bez rozrywania; poniżej częstotliwości monitora klatki trwają 1 lub 2 odświeżenia (przycinanie). "
           "Adaptacyjna (FIFO Relaxed): jak Włączona, ale spóźniona klatka pojawia się od razu z rozrywaniem zamiast czekać na kolejne odświeżenie. "
           "Najnowsza (FIFO Latest Ready): jak Włączona, zawsze pokazuje najnowszą gotową klatkę."),
    "ru": (("Выкл. (Immediate)", "Без разрывов (Mailbox)", "Вкл. (FIFO)", "Адаптивная (FIFO Relaxed)",
            "Новейший кадр (FIFO Latest Ready)"),
           "Как каждый кадр попадает на экран. Выкл. (Immediate): сразу, с разрывами изображения, минимальная задержка. "
           "Без разрывов (Mailbox): самый новый кадр при каждом обновлении монитора, без разрывов и без ожидания монитора. "
           "Вкл. (FIFO): очередь, без разрывов; ниже частоты монитора кадры чередуются между 1 и 2 обновлениями (подтормаживания). "
           "Адаптивная (FIFO Relaxed): как Вкл., но запоздавший кадр показывается сразу с разрывом, а не ждёт ещё одно обновление. "
           "Новейший кадр (FIFO Latest Ready): как Вкл., всегда показывает самый новый готовый кадр."),
    "ja": (("オフ（Immediate）", "ティアリングなし（Mailbox）", "オン（FIFO）", "アダプティブ（FIFO Relaxed）",
            "最新フレーム（FIFO Latest Ready）"),
           "各フレームの表示方法です。オフ（Immediate）：すぐに表示、ティアリングあり、遅延が最小。"
           "ティアリングなし（Mailbox）：モニターの更新ごとに最新のフレームを表示、ティアリングなし、モニターを待ちません。"
           "オン（FIFO）：キュー方式でティアリングなし。モニターのレートを下回ると1回と2回の更新が交互になります（カクつき）。"
           "アダプティブ（FIFO Relaxed）：オンと同じですが、遅れたフレームはもう1回の更新を待たずにティアリング付きですぐ表示します。"
           "最新フレーム（FIFO Latest Ready）：オンと同じで、常に完成した最新のフレームを表示します。"),
}
for _code, (_names, _info) in VSYNC_TEXT.items():
    TEXTS[_code].update(dict(zip(VSYNC_MODES, _names)))
# The game's post-processing effects (gow3.ini post_effects_off, a list of these names; also in the
# game's Options > PC SETTINGS, live): the button that opens their window, its note, and the
# effects' names in POST_EFFECTS order (src/runtime_post_effects.h).
POST_EFFECTS = ("motion_blur", "depth_of_field", "bloom", "lens_flare", "light_shafts", "vignette",
                "film_grain", "color_grading")
POST_TEXT = {
    "pt": ("Efeitos de pós-processamento...", "Marque os efeitos que o jogo deve desenhar. Também dá para mudar durante o jogo em Opções > CONFIGURAÇÕES DE PC, sem reiniciar.",
           ("Desfoque de movimento", "Profundidade de campo", "Bloom (brilho em volta das luzes)", "Reflexo de lente do sol",
            "Feixes de luz (raios de sol na tela)", "Vinheta (bordas escuras)", "Granulação de filme", "Correção de cor (LUT)")),
    "en": ("Post-processing effects...", "Tick the effects the game should draw. They can also be changed in game in Options > PC SETTINGS, without restarting.",
           ("Motion blur", "Depth of field", "Bloom (glow around lights)", "Sun lens flare",
            "Light shafts (screen-space sun rays)", "Vignette (dark edges)", "Film grain", "Color grading (LUT)")),
    "es": ("Efectos de posprocesado...", "Marca los efectos que el juego debe dibujar. También se pueden cambiar durante el juego en Opciones > AJUSTES DE PC, sin reiniciar.",
           ("Desenfoque de movimiento", "Profundidad de campo", "Bloom (resplandor de las luces)", "Destello de lente del sol",
            "Rayos de luz (rayos de sol en pantalla)", "Viñeta (bordes oscuros)", "Grano de película", "Corrección de color (LUT)")),
    "fr": ("Effets de post-traitement...", "Cochez les effets que le jeu doit dessiner. Ils se changent aussi en jeu dans Options > PARAMÈTRES PC, sans redémarrer.",
           ("Flou de mouvement", "Profondeur de champ", "Bloom (halo des lumières)", "Reflets d'objectif du soleil",
            "Rayons de lumière (rayons du soleil à l'écran)", "Vignettage (bords sombres)", "Grain de pellicule", "Étalonnage des couleurs (LUT)")),
    "de": ("Nachbearbeitungseffekte...", "Die Effekte ankreuzen, die das Spiel zeichnen soll. Sie lassen sich auch im Spiel unter Optionen > PC-EINSTELLUNGEN ändern, ohne Neustart.",
           ("Bewegungsunschärfe", "Tiefenschärfe", "Bloom (Leuchten um Lichter)", "Linsenreflexe der Sonne",
            "Lichtstrahlen (Sonnenstrahlen im Bild)", "Vignettierung (dunkle Ränder)", "Filmkorn", "Farbkorrektur (LUT)")),
    "it": ("Effetti di post-elaborazione...", "Seleziona gli effetti che il gioco deve disegnare. Si possono cambiare anche in gioco in Opzioni > IMPOSTAZIONI PC, senza riavviare.",
           ("Sfocatura di movimento", "Profondità di campo", "Bloom (alone delle luci)", "Riflessi dell'obiettivo del sole",
            "Raggi di luce (raggi del sole sullo schermo)", "Vignettatura (bordi scuri)", "Grana della pellicola", "Correzione colore (LUT)")),
    "pl": ("Efekty postprocessingu...", "Zaznacz efekty, które gra ma rysować. Można je też zmienić w grze w Opcje > USTAWIENIA PC, bez restartu.",
           ("Rozmycie ruchu", "Głębia ostrości", "Bloom (poświata świateł)", "Odblaski obiektywu od słońca",
            "Snopy światła (promienie słońca na ekranie)", "Winieta (ciemne brzegi)", "Ziarno filmowe", "Korekcja kolorów (LUT)")),
    "ru": ("Эффекты постобработки...", "Отметьте эффекты, которые игра должна рисовать. Их можно менять и в игре: Параметры > НАСТРОЙКИ ПК, без перезапуска.",
           ("Размытие в движении", "Глубина резкости", "Bloom (свечение вокруг источников)", "Блики объектива от солнца",
            "Световые лучи (солнечные лучи на экране)", "Виньетка (тёмные края)", "Зернистость плёнки", "Цветокоррекция (LUT)")),
    "ja": ("ポストプロセス効果...", "ゲームで描画する効果にチェックを入れます。ゲーム中も オプション > PC設定 で再起動なしに変更できます。",
           ("モーションブラー", "被写界深度", "ブルーム（光のにじみ）", "太陽のレンズフレア",
            "光の筋（画面上の太陽光線）", "ビネット（周辺減光）", "フィルムグレイン", "カラーグレーディング（LUT）")),
}
for _code, (_button, _note, _names) in POST_TEXT.items():
    TEXTS[_code].update({"post_effects": _button, "post_note": _note})
    TEXTS[_code].update({"post_" + _name: _text for _name, _text in zip(POST_EFFECTS, _names)})


# The shadow and light options that are not the PS4's look or cost GPU time (29 Nov 2026): the PS4
# Pro's shadows, the camera-ray volumetric light and the extra fire/lamp shadows, in a window of their
# own like the post-processing effects; all off by default.
LIGHT_OPTIONS = ("pro_shadows", "volumetric_rays", "extra_shadows")
LIGHT_TEXT = {
    "pt": ("Melhorias gráficas...", "Opções de sombras e iluminação além do visual do PS4. Todas pesam um pouco mais na GPU."),
    "en": ("Graphics enhancements...", "Shadow and lighting options beyond the PS4's look. Each costs some GPU time."),
    "es": ("Mejoras gráficas...", "Opciones de sombras e iluminación además del aspecto de PS4. Cada una cuesta algo de GPU."),
    "fr": ("Améliorations graphiques...", "Options d'ombres et d'éclairage au-delà du rendu PS4. Chacune coûte un peu de GPU."),
    "de": ("Grafikverbesserungen...", "Schatten- und Beleuchtungsoptionen über den PS4-Look hinaus. Jede kostet etwas GPU-Leistung."),
    "it": ("Miglioramenti grafici...", "Opzioni di ombre e illuminazione oltre l'aspetto PS4. Ognuna costa un po' di GPU."),
    "pl": ("Ulepszenia grafiki...", "Opcje cieni i oświetlenia poza wyglądem z PS4. Każda zużywa trochę GPU."),
    "ru": ("Улучшения графики...", "Параметры теней и освещения сверх вида PS4. Каждый стоит немного нагрузки на GPU."),
    "ja": ("グラフィック強化...", "PS4の見た目を超える影と照明のオプション。どれもGPU負荷が少し増えます。"),
}
for _code in TEXTS:
    _button, _note = LIGHT_TEXT.get(_code, LIGHT_TEXT["en"])
    TEXTS[_code].update({"light_options": _button, "light_note": _note})


def post_effects_off(ini, switches):
    """The effects switched off: gow3.ini's list, else (a file from before 26 Nov 2026) the motion
    blur as the launcher's old switch had it (off by default)."""
    if "post_effects_off" in ini:
        return {name for name in ini["post_effects_off"].split(",") if name.strip() in POST_EFFECTS}
    return set() if switches.get("motion_blur") else {"motion_blur"}
# What each option of the main screen does, shown by its (i) icon (English for a missing text).
INFO_TEXT = {
    "pt": {
        "upscaler": "Desenha a cena menor e amplia para a tela (FSR 3, DLSS em placas NVIDIA RTX, XeSS ou TAA). Desligado: tamanho nativo.",
        "quality": "Quanto o upscaler reduz a cena antes de ampliar: Qualidade reduz pouco, Ultra desempenho reduz mais (mais FPS, menos nitidez).",
        "vsync": "Sincroniza com a taxa do monitor: sem cortes na imagem, mas com um pouco mais de atraso nos comandos.",
        "ambient_half": "Desenha as sombras suaves de contato (personagens, veículos, objetos) em meia resolução em vez de um quarto: o contorno claro onde pés e rodas tocam o chão fica com metade da largura. Custa um pouco de desempenho.",
        "quarter_depth": "Mistura essas sombras usando a profundidade do mesmo pixel em que foram calculadas, em vez da do pixel mais distante: menos contorno claro ou escuro na borda dos personagens. Sem custo perceptível.",
        "motion_blur": "Desfoque de movimento do jogo ao girar a câmera e em objetos rápidos.",
        "post_effects": "Liga ou desliga cada efeito de pós-processamento do jogo: desfoque de movimento, profundidade de campo, bloom, reflexo de lente, feixes de luz, vinheta, granulação e correção de cor.",
        "light_options": "Sombras do PS4 Pro, luz volumétrica por raios e sombras extras de fogo e lampiões. Todas desligadas por padrão.",
        "job_sleep": "As threads de trabalho do jogo dormem quando não há tarefa, em vez de ficarem girando: menos uso de CPU e calor, mesmo desempenho.",
        "profile": "Grava um perfil de desempenho para diagnóstico de problemas (cerca de 10% menos FPS). Deixe desligado para jogar.",
        "background_shaders": "Compila shaders novos em segundo plano: menos travadas, mas algum objeto pode aparecer um instante depois. Desligado: o jogo espera cada shader.",
        "shader_prep": "Na próxima vez que o jogo abrir, traduz de uma vez os shaders do jogo inteiro a partir dos seus próprios arquivos do jogo, e depois o driver da placa de vídeo os compila (a tela de carregamento mostra o tempo restante). Leva uns 3 a 10 minutos, mais em CPUs lentos ou HDs, uma única vez e de novo depois de atualizar o driver de vídeo. Esc (ou Círculo / B no controle) pula, e continua na próxima vez que o jogo abrir. Depois as áreas novas quase não param para compilar shaders. Desligado: cada shader é compilado quando o jogo o usa pela primeira vez.",
        "pro_shadows": "Sombras do sol e das luzes em resolução maior, como no PS4 Pro: mais nítidas e um pouco mais pesadas.",
        "volumetric_rays": "Calcula a luz volumétrica do sol, da lua, dos holofotes e das lanternas por raios da câmera, em vez das linhas do jogo: sem degraus nos feixes, sem halo em volta dos personagens e sem retângulos nas aberturas. Não é o visual do PS4 e custa um pouco mais de GPU.",
        "extra_shadows": "Molotovs, barris em chamas, lampiões de querosene e as luzes das bancadas de armas projetam sombras nos personagens e no cenário. Não é o visual do PS4 e pode pesar na GPU em cenas com várias dessas luzes. Também em Opções > PC SETTINGS no jogo.",
        "vram": "Para placas de vídeo de 2 ou 3 GB. Usa menos memória de vídeo: reservas menores, texturas antigas descartadas mais cedo e, quando a placa enche, dados vão para a memória do sistema em vez de fechar o jogo. Automático liga sozinho em placas de até 3 GB. Escolher 2-3 GB também desmarca as sombras do PS4 Pro. Combine com 1280x720 ou 1600x900 (ou um upscaler). Também carrega os shaders salvos só quando o jogo precisa deles, em vez de todos ao abrir: usa muito menos RAM.",
        "aniso": "Mantém as texturas nítidas em superfícies vistas de lado, como chão, estradas e paredes. Padrão do jogo: a filtragem do próprio jogo. 16x é a mais nítida e custa pouco de GPU na maioria das placas. Também dá para mudar durante o jogo em Opções > CONFIGURAÇÕES DE PC.",
        "texture_quality": "Baixa para de carregar as versões em alta resolução das texturas: superfícies mais borradas, cerca de 200 MB a menos de memória de vídeo e menos leitura do disco. Ajuda placas de 2 GB e discos lentos; não é ligada sozinha pelo modo de memória de vídeo. Também dá para mudar durante o jogo em Opções > CONFIGURAÇÕES DE PC.",
        "detail_distance": "Até que distância objetos e personagens mantêm os modelos detalhados, em vez de trocar por versões mais simples. 100%: a distância do próprio jogo. Mais alto deixa o cenário distante mais detalhado e custa algum FPS. Também dá para mudar durante o jogo em Opções > CONFIGURAÇÕES DE PC.",
    },
    "en": {
        "upscaler": "Draws the scene smaller and scales it to the screen (FSR 3, DLSS on NVIDIA RTX cards, XeSS, or TAA). Off: native size.",
        "quality": "How much the upscaler shrinks the scene first: Quality a little, Ultra performance the most (more FPS, less sharpness).",
        "vsync": "Syncs to the monitor's refresh rate: no tearing, slightly more input delay.",
        "ambient_half": "Draws the soft contact shadows (characters, vehicles, props) at half resolution instead of a quarter: the light outline where feet and wheels touch the ground is half as wide. Costs some performance.",
        "quarter_depth": "Blends those shadows with the depth of the pixel they were computed at instead of the farthest one: less light or dark outline along characters' edges. No noticeable cost.",
        "motion_blur": "The game's motion blur when turning the camera and on fast objects.",
        "post_effects": "Turns each of the game's post-processing effects on or off: motion blur, depth of field, bloom, lens flare, light shafts, vignette, film grain and color grading.",
        "light_options": "The PS4 Pro's shadows, ray-traced volumetric light and extra shadows from fire and lamps. All off by default.",
        "job_sleep": "The game's worker threads sleep when they have nothing to do instead of spinning: less CPU use and heat, same performance.",
        "profile": "Records a performance profile to diagnose problems (about 10% fewer FPS). Keep it off to play.",
        "background_shaders": "Compiles new shaders in the background: fewer stutters, but an object may appear a moment late. Off: the game waits for each shader.",
        "shader_prep": "The next time the game starts, it translates the shaders of the whole game at once from your own game files, and then the graphics driver compiles them (the loading screen shows the time left). It takes about 3 to 10 minutes, longer on slow CPUs or hard drives, once and again after a graphics driver update. Esc (or Circle / B on the controller) skips it, and it continues the next time the game starts. Afterwards new areas barely stop to compile shaders. Off: each shader is compiled when the game first uses it.",
        "pro_shadows": "Sun and light shadows at a higher resolution, as on a PS4 Pro: sharper and a little heavier.",
        "volumetric_rays": "Computes the sun's, moon's, spotlights' and flashlights' volumetric light from camera rays instead of the game's lines: no steps in the beams, no halo around characters and no boxes at openings. Not the PS4's look, and it costs a little more GPU time.",
        "extra_shadows": "Molotovs, burning barrels, kerosene lanterns and workbench lamps cast shadows on characters and the scene. Not the PS4's look, and it can cost GPU time in scenes with several of these lights. Also in Options > PC SETTINGS in the game.",
        "vram": "For 2 or 3 GB graphics cards. Uses less video memory: smaller reserves, old textures dropped sooner and, when the card is full, data goes to system memory instead of closing the game. Automatic turns it on by itself on cards of up to 3 GB. Choosing 2-3 GB also unticks PS4 Pro shadows. Pair it with 1280x720 or 1600x900 (or an upscaler). It also loads saved shaders only when the game needs them instead of all of them at start: much less RAM.",
        "aniso": "Keeps textures sharp on surfaces seen at an angle, such as floors, roads and walls. Off: the game's own filtering. 16x is the sharpest and costs little GPU time on most cards. It can also be changed during play in Options > PC SETTINGS.",
        "texture_quality": "Low stops loading the textures' high-resolution versions: blurrier surfaces, about 200 MB less video memory and less disk reading. It helps 2 GB cards and slow disks; the video memory mode does not turn it on by itself. It can also be changed during play in Options > PC SETTINGS.",
        "detail_distance": "How far away objects and characters keep their detailed models instead of switching to simpler ones. 100%: the game's own distance. Higher makes distant scenery more detailed and costs some FPS. It can also be changed during play in Options > PC SETTINGS.",
    },
    "es": {
        "upscaler": "Dibuja la escena más pequeña y la amplía a la pantalla (FSR 3, DLSS en tarjetas NVIDIA RTX, XeSS o TAA). Desactivado: tamaño nativo.",
        "quality": "Cuánto reduce el escalador la escena antes de ampliarla: Calidad un poco, Ultra rendimiento lo máximo (más FPS, menos nitidez).",
        "vsync": "Se sincroniza con la frecuencia del monitor: sin cortes en la imagen, con algo más de retraso en los controles.",
        "ambient_half": "Dibuja las sombras suaves de contacto (personajes, vehículos, objetos) a media resolución en lugar de un cuarto: el contorno claro donde los pies y las ruedas tocan el suelo es la mitad de ancho. Cuesta algo de rendimiento.",
        "quarter_depth": "Mezcla esas sombras con la profundidad del píxel en que se calcularon en lugar de la del más lejano: menos contorno claro u oscuro en el borde de los personajes. Sin coste apreciable.",
        "motion_blur": "El desenfoque de movimiento del juego al girar la cámara y en objetos rápidos.",
        "light_options": "Sombras del PS4 Pro, luz volumétrica por rayos de cámara y sombras extra de fuego y lámparas. Todas desactivadas por defecto.",
        "job_sleep": "Los hilos de trabajo del juego duermen cuando no tienen tareas en lugar de girar en vacío: menos uso de CPU y calor, mismo rendimiento.",
        "profile": "Graba un perfil de rendimiento para diagnosticar problemas (alrededor de un 10% menos de FPS). Déjalo desactivado para jugar.",
        "background_shaders": "Compila los shaders nuevos en segundo plano: menos tirones, pero un objeto puede aparecer un instante después. Desactivado: el juego espera cada shader.",
        "shader_prep": "La próxima vez que se inicie el juego, traduce los shaders de todo el juego de una vez a partir de tus propios archivos del juego, y luego el controlador de la tarjeta gráfica los compila (la pantalla de carga muestra el tiempo restante). Tarda unos 3 a 10 minutos, más en CPUs lentas o discos duros lentos, una vez y de nuevo tras actualizar el controlador de vídeo. Esc (o Círculo / B en el mando) lo omite, y continúa la próxima vez que se inicie el juego. Después, las áreas nuevas apenas se detienen a compilar shaders. Desactivado: cada shader se compila la primera vez que el juego lo usa.",
        "pro_shadows": "Sombras del sol y de las luces a mayor resolución, como en PS4 Pro: más nítidas y algo más exigentes.",
        "volumetric_rays": "Calcula la luz volumétrica del sol, la luna, los focos y las linternas con rayos de cámara en lugar de las líneas del juego: sin escalones en los haces, sin halo alrededor de los personajes ni rectángulos en las aberturas. No es el aspecto de PS4 y cuesta algo más de GPU.",
        "extra_shadows": "Los cócteles molotov, barriles en llamas, lámparas de queroseno y las luces de las mesas de trabajo proyectan sombras sobre los personajes y el escenario. No es el aspecto de PS4 y puede costar GPU en escenas con varias de estas luces. También en Opciones > PC SETTINGS en el juego.",
        "vram": "Para tarjetas gráficas de 2 o 3 GB. Usa menos memoria de vídeo: reservas más pequeñas, texturas viejas descartadas antes y, cuando la tarjeta se llena, los datos van a la memoria del sistema en lugar de cerrar el juego. Automático lo activa solo en tarjetas de hasta 3 GB. Elegir 2-3 GB también desmarca las sombras de PS4 Pro. Combínalo con 1280x720 o 1600x900 (o un upscaler). También carga los shaders guardados solo cuando el juego los necesita, en lugar de todos al iniciar: mucha menos RAM.",
        "aniso": "Mantiene nítidas las texturas en superficies vistas en ángulo, como suelos, carreteras y paredes. Desactivado: el filtrado propio del juego. 16x es la más nítida y consume poca GPU en la mayoría de las tarjetas. También se puede cambiar durante la partida en Opciones > AJUSTES DE PC.",
        "texture_quality": "Baja deja de cargar las versiones de alta resolución de las texturas: superficies más borrosas, unos 200 MB menos de memoria de vídeo y menos lectura del disco. Ayuda a tarjetas de 2 GB y discos lentos; el modo de memoria de vídeo no lo activa por sí solo. También se puede cambiar durante la partida en Opciones > AJUSTES DE PC.",
        "detail_distance": "Hasta qué distancia mantienen los objetos y personajes sus modelos detallados en lugar de cambiar a versiones más simples. 100%: la distancia del propio juego. Más alto hace el escenario lejano más detallado y cuesta algo de FPS. También se puede cambiar durante la partida en Opciones > AJUSTES DE PC.",
    },
    "fr": {
        "upscaler": "Dessine la scène plus petite puis l'agrandit à l'écran (FSR 3, DLSS sur les cartes NVIDIA RTX, XeSS ou TAA). Désactivé : taille native.",
        "quality": "À quel point l'upscaler réduit la scène avant de l'agrandir : Qualité un peu, Ultra performance le plus (plus de FPS, moins de netteté).",
        "vsync": "Se synchronise sur la fréquence de l'écran : pas de déchirure de l'image, un peu plus de latence des commandes.",
        "ambient_half": "Dessine les ombres de contact douces (personnages, véhicules, objets) en demi-résolution au lieu d'un quart : le contour clair là où les pieds et les roues touchent le sol est deux fois moins large. Coûte un peu de performances.",
        "quarter_depth": "Mélange ces ombres avec la profondeur du pixel où elles ont été calculées au lieu du plus éloigné : moins de contour clair ou sombre au bord des personnages. Sans coût notable.",
        "motion_blur": "Le flou de mouvement du jeu en tournant la caméra et sur les objets rapides.",
        "light_options": "Ombres de la PS4 Pro, lumière volumétrique par rayons de caméra et ombres supplémentaires du feu et des lampes. Toutes désactivées par défaut.",
        "job_sleep": "Les threads de travail du jeu dorment quand ils n'ont rien à faire au lieu de tourner à vide : moins de CPU et de chaleur, mêmes performances.",
        "profile": "Enregistre un profil de performances pour diagnostiquer un problème (environ 10 % de FPS en moins). Laissez-le désactivé pour jouer.",
        "background_shaders": "Compile les nouveaux shaders en arrière-plan : moins de saccades, mais un objet peut apparaître un instant plus tard. Désactivé : le jeu attend chaque shader.",
        "shader_prep": "Au prochain lancement du jeu, les shaders de tout le jeu sont traduits d'un coup à partir de vos propres fichiers de jeu, puis le pilote de la carte graphique les compile (l'écran de chargement affiche le temps restant). Cela prend environ 3 à 10 minutes, plus long sur les processeurs lents ou les disques durs lents, une seule fois et à nouveau après une mise à jour du pilote graphique. Esc (ou Rond / B sur la manette) passe cette étape, et elle reprend au prochain lancement du jeu. Ensuite, les nouvelles zones s'arrêtent à peine pour compiler les shaders. Désactivé : chaque shader est compilé la première fois que le jeu l'utilise.",
        "pro_shadows": "Ombres du soleil et des lumières en plus haute résolution, comme sur PS4 Pro : plus nettes et un peu plus gourmandes.",
        "volumetric_rays": "Calcule la lumière volumétrique du soleil, de la lune, des projecteurs et des lampes torches par des rayons de caméra au lieu des lignes du jeu : sans paliers dans les rayons, sans halo autour des personnages ni rectangles aux ouvertures. Ce n'est pas le rendu PS4 et cela coûte un peu plus de GPU.",
        "extra_shadows": "Les cocktails Molotov, les barils en feu, les lanternes à kérosène et les lampes d'établi projettent des ombres sur les personnages et le décor. Ce n'est pas le rendu PS4 et cela peut coûter du temps GPU dans les scènes avec plusieurs de ces lumières. Aussi dans Options > PC SETTINGS dans le jeu.",
        "vram": "Pour les cartes graphiques de 2 ou 3 Go. Utilise moins de mémoire vidéo : réserves plus petites, anciennes textures libérées plus tôt et, quand la carte est pleine, les données vont en mémoire système au lieu de fermer le jeu. Automatique l'active tout seul sur les cartes jusqu'à 3 Go. Choisir 2-3 Go décoche aussi les ombres PS4 Pro. À combiner avec 1280x720 ou 1600x900 (ou un upscaler). Il charge aussi les shaders enregistrés seulement quand le jeu en a besoin, au lieu de tous au démarrage : beaucoup moins de RAM.",
        "aniso": "Garde les textures nettes sur les surfaces vues en biais, comme les sols, les routes et les murs. Désactivé : le filtrage du jeu. 16x est la plus nette et coûte peu de GPU sur la plupart des cartes. Modifiable aussi en jeu dans Options > PARAMÈTRES PC.",
        "texture_quality": "Basse arrête de charger les versions haute résolution des textures : surfaces plus floues, environ 200 Mo de mémoire vidéo en moins et moins de lectures du disque. Aide les cartes de 2 Go et les disques lents ; le mode mémoire vidéo ne l'active pas tout seul. Modifiable aussi en jeu dans Options > PARAMÈTRES PC.",
        "detail_distance": "Jusqu'à quelle distance les objets et personnages gardent leurs modèles détaillés au lieu de passer à des versions plus simples. 100 % : la distance du jeu. Plus haut rend le décor lointain plus détaillé et coûte un peu de FPS. Modifiable aussi en jeu dans Options > PARAMÈTRES PC.",
    },
    "de": {
        "upscaler": "Zeichnet die Szene kleiner und skaliert sie auf den Bildschirm (FSR 3, DLSS auf NVIDIA-RTX-Karten, XeSS oder TAA). Aus: native Größe.",
        "quality": "Wie stark der Upscaler die Szene vorher verkleinert: Qualität wenig, Ultra-Leistung am meisten (mehr FPS, weniger Schärfe).",
        "vsync": "Synchronisiert mit der Bildwiederholrate des Monitors: kein Tearing, etwas mehr Eingabeverzögerung.",
        "ambient_half": "Zeichnet die weichen Kontaktschatten (Figuren, Fahrzeuge, Objekte) in halber statt viertel Auflösung: Der helle Rand, wo Füße und Räder den Boden berühren, ist halb so breit. Kostet etwas Leistung.",
        "quarter_depth": "Mischt diese Schatten mit der Tiefe des Pixels, an dem sie berechnet wurden, statt mit der des entferntesten: weniger heller oder dunkler Rand an den Kanten der Figuren. Ohne spürbare Kosten.",
        "motion_blur": "Die Bewegungsunschärfe des Spiels beim Drehen der Kamera und bei schnellen Objekten.",
        "light_options": "Schatten der PS4 Pro, volumetrisches Licht per Kamerastrahlen und zusätzliche Schatten von Feuer und Lampen. Alle standardmäßig aus.",
        "job_sleep": "Die Arbeits-Threads des Spiels schlafen, wenn sie nichts zu tun haben, statt zu kreisen: weniger CPU-Last und Wärme, gleiche Leistung.",
        "profile": "Zeichnet ein Leistungsprofil zur Fehlersuche auf (etwa 10 % weniger FPS). Zum Spielen ausgeschaltet lassen.",
        "background_shaders": "Kompiliert neue Shader im Hintergrund: weniger Ruckler, aber ein Objekt kann einen Moment später erscheinen. Aus: Das Spiel wartet auf jeden Shader.",
        "shader_prep": "Beim nächsten Start des Spiels werden die Shader des gesamten Spiels auf einmal aus deinen eigenen Spieldateien übersetzt, danach kompiliert der Grafiktreiber sie (der Ladebildschirm zeigt die verbleibende Zeit). Das dauert etwa 3 bis 10 Minuten, auf langsamen CPUs oder Festplatten länger, einmalig und erneut nach einem Grafiktreiber-Update. Esc (oder Kreis / B am Controller) überspringt es, und es wird beim nächsten Start des Spiels fortgesetzt. Danach stocken neue Bereiche kaum noch beim Kompilieren der Shader. Aus: Jeder Shader wird kompiliert, wenn das Spiel ihn zum ersten Mal verwendet.",
        "pro_shadows": "Sonnen- und Lichtschatten in höherer Auflösung wie auf der PS4 Pro: schärfer und etwas anspruchsvoller.",
        "volumetric_rays": "Berechnet das volumetrische Licht von Sonne, Mond, Scheinwerfern und Taschenlampen mit Kamerastrahlen statt mit den Linien des Spiels: keine Stufen in den Strahlen, kein Halo um Figuren, keine Rechtecke an Öffnungen. Nicht der PS4-Look und etwas mehr GPU-Last.",
        "extra_shadows": "Molotow-Cocktails, brennende Fässer, Kerosinlaternen und Werkbankleuchten werfen Schatten auf Figuren und Szenerie. Nicht der PS4-Look, und in Szenen mit mehreren dieser Lichter kann es etwas mehr GPU-Last kosten. Auch in Optionen > PC SETTINGS im Spiel.",
        "vram": "Für Grafikkarten mit 2 oder 3 GB. Verbraucht weniger Videospeicher: kleinere Reserven, alte Texturen werden früher verworfen, und wenn die Karte voll ist, landen Daten im Systemspeicher, statt das Spiel zu beenden. Automatisch schaltet ihn bei Karten bis 3 GB selbst ein. 2-3 GB entfernt auch das Häkchen bei den PS4-Pro-Schatten. Am besten mit 1280x720 oder 1600x900 (oder einem Upscaler). Gespeicherte Shader werden außerdem erst geladen, wenn das Spiel sie braucht, statt alle beim Start: viel weniger RAM.",
        "aniso": "Hält Texturen auf schräg gesehenen Flächen scharf, etwa auf Böden, Straßen und Wänden. Aus: die eigene Filterung des Spiels. 16x ist am schärfsten und kostet auf den meisten Karten wenig GPU-Leistung. Auch während des Spiels änderbar unter Optionen > PC-EINSTELLUNGEN.",
        "texture_quality": "Niedrig lädt die hochauflösenden Texturen nicht mehr: unschärfere Oberflächen, etwa 200 MB weniger Videospeicher und weniger Festplattenzugriffe. Hilft bei 2-GB-Karten und langsamen Festplatten; der Videospeicher-Modus schaltet sie nicht von selbst ein. Auch während des Spiels änderbar unter Optionen > PC-EINSTELLUNGEN.",
        "detail_distance": "Bis zu welcher Entfernung Objekte und Figuren ihre detaillierten Modelle behalten, statt auf einfachere umzuschalten. 100 %: die Distanz des Spiels. Höher macht die entfernte Umgebung detaillierter und kostet etwas FPS. Auch während des Spiels änderbar unter Optionen > PC-EINSTELLUNGEN.",
    },
    "it": {
        "upscaler": "Disegna la scena più piccola e la ingrandisce sullo schermo (FSR 3, DLSS sulle schede NVIDIA RTX, XeSS o TAA). Disattivato: dimensione nativa.",
        "quality": "Quanto l'upscaler riduce la scena prima di ingrandirla: Qualità poco, Prestazioni ultra al massimo (più FPS, meno nitidezza).",
        "vsync": "Si sincronizza con la frequenza del monitor: niente tearing, un po' più di ritardo nei comandi.",
        "ambient_half": "Disegna le ombre di contatto morbide (personaggi, veicoli, oggetti) a metà risoluzione invece che a un quarto: il contorno chiaro dove piedi e ruote toccano il suolo è largo la metà. Costa un po' di prestazioni.",
        "quarter_depth": "Fonde queste ombre con la profondità del pixel in cui sono state calcolate invece che con quella del più lontano: meno contorno chiaro o scuro ai bordi dei personaggi. Nessun costo percepibile.",
        "motion_blur": "Il motion blur del gioco quando si ruota la telecamera e sugli oggetti veloci.",
        "light_options": "Ombre della PS4 Pro, luce volumetrica a raggi dalla telecamera e ombre extra da fuoco e lampade. Tutte disattivate di default.",
        "job_sleep": "I thread di lavoro del gioco dormono quando non hanno nulla da fare invece di girare a vuoto: meno uso della CPU e calore, stesse prestazioni.",
        "profile": "Registra un profilo delle prestazioni per diagnosticare problemi (circa il 10% di FPS in meno). Lascialo disattivato per giocare.",
        "background_shaders": "Compila i nuovi shader in background: meno scatti, ma un oggetto può comparire un istante dopo. Disattivato: il gioco attende ogni shader.",
        "shader_prep": "Al prossimo avvio del gioco, vengono tradotti in una volta sola gli shader di tutto il gioco a partire dai tuoi file di gioco, poi il driver della scheda video li compila (la schermata di caricamento mostra il tempo rimanente). Richiede dai 3 ai 10 minuti circa, più a lungo su CPU lente o dischi lenti, una volta sola e di nuovo dopo un aggiornamento del driver video. Esc (o Cerchio / B sul controller) lo salta e continua al prossimo avvio del gioco. Dopo, le nuove aree si fermano appena per compilare gli shader. Disattivato: ogni shader viene compilato la prima volta che il gioco lo usa.",
        "pro_shadows": "Ombre del sole e delle luci a risoluzione più alta, come su PS4 Pro: più nitide e un po' più pesanti.",
        "volumetric_rays": "Calcola la luce volumetrica di sole, luna, fari e torce con raggi dalla telecamera invece che con le linee del gioco: niente gradini nei fasci, niente alone attorno ai personaggi né rettangoli nelle aperture. Non è l'aspetto PS4 e costa un po' più di GPU.",
        "extra_shadows": "Molotov, barili in fiamme, lanterne a cherosene e lampade da banco proiettano ombre su personaggi e scenario. Non è l'aspetto PS4 e in scene con più di queste luci può costare più GPU. Anche in Opzioni > PC SETTINGS nel gioco.",
        "vram": "Per schede video da 2 o 3 GB. Usa meno memoria video: riserve più piccole, texture vecchie scartate prima e, quando la scheda è piena, i dati vanno nella memoria di sistema invece di chiudere il gioco. Automatico la attiva da solo sulle schede fino a 3 GB. Scegliere 2-3 GB toglie anche la spunta alle ombre PS4 Pro. Abbinala a 1280x720 o 1600x900 (o a un upscaler). Carica inoltre gli shader salvati solo quando servono al gioco, invece di tutti all'avvio: molta meno RAM.",
        "aniso": "Mantiene nitide le texture su superfici viste di sbieco, come pavimenti, strade e muri. Disattivato: il filtraggio del gioco. 16x è la più nitida e costa poca GPU sulla maggior parte delle schede. Si può cambiare anche durante il gioco in Opzioni > IMPOSTAZIONI PC.",
        "texture_quality": "Bassa smette di caricare le versioni ad alta risoluzione delle texture: superfici più sfocate, circa 200 MB in meno di memoria video e meno letture dal disco. Aiuta le schede da 2 GB e i dischi lenti; la modalità memoria video non la attiva da sola. Si può cambiare anche durante il gioco in Opzioni > IMPOSTAZIONI PC.",
        "detail_distance": "Fino a che distanza oggetti e personaggi mantengono i modelli dettagliati invece di passare a versioni più semplici. 100%: la distanza del gioco. Valori più alti rendono l'ambientazione lontana più dettagliata e costano un po' di FPS. Si può cambiare anche durante il gioco in Opzioni > IMPOSTAZIONI PC.",
    },
    "pl": {
        "upscaler": "Rysuje scenę w mniejszym rozmiarze i skaluje ją do ekranu (FSR 3, DLSS na kartach NVIDIA RTX, XeSS lub TAA). Wyłączone: rozmiar natywny.",
        "quality": "Jak bardzo upscaler najpierw zmniejsza scenę: Jakość trochę, Ultra wydajność najbardziej (więcej FPS, mniej ostrości).",
        "vsync": "Synchronizuje z odświeżaniem monitora: bez rozrywania obrazu, nieco większe opóźnienie sterowania.",
        "ambient_half": "Rysuje miękkie cienie kontaktowe (postacie, pojazdy, obiekty) w połowie rozdzielczości zamiast w ćwierci: jasna obwódka tam, gdzie stopy i koła dotykają podłoża, jest o połowę węższa. Kosztuje trochę wydajności.",
        "quarter_depth": "Miesza te cienie z głębią piksela, w którym zostały obliczone, zamiast najdalszego: mniej jasnych lub ciemnych obwódek na krawędziach postaci. Bez zauważalnego kosztu.",
        "motion_blur": "Rozmycie ruchu w grze przy obracaniu kamery i przy szybkich obiektach.",
        "light_options": "Cienie z PS4 Pro, wolumetryczne światło promieniami z kamery i dodatkowe cienie od ognia i lamp. Wszystko wyłączone domyślnie.",
        "job_sleep": "Wątki robocze gry usypiają, gdy nie mają zadań, zamiast kręcić się w pętli: mniejsze użycie CPU i mniej ciepła, ta sama wydajność.",
        "profile": "Zapisuje profil wydajności do diagnozowania problemów (około 10% mniej FPS). Do gry zostaw wyłączone.",
        "background_shaders": "Kompiluje nowe shadery w tle: mniej przycięć, ale obiekt może pojawić się chwilę później. Wyłączone: gra czeka na każdy shader.",
        "shader_prep": "Przy następnym uruchomieniu gry wszystkie shadery z całej gry są tłumaczone naraz na podstawie twoich własnych plików gry, a potem sterownik karty graficznej je kompiluje (ekran ładowania pokazuje pozostały czas). Trwa to około 3 do 10 minut, dłużej na wolnych procesorach lub dyskach twardych; jednorazowo i ponownie po aktualizacji sterownika karty graficznej. Esc (albo Kółko / B na padzie) pomija to, a proces wznawia się przy następnym uruchomieniu gry. Potem nowe obszary prawie nie zatrzymują się na kompilację shaderów. Wyłączone: każdy shader jest kompilowany, gdy gra po raz pierwszy go użyje.",
        "pro_shadows": "Cienie od słońca i świateł w wyższej rozdzielczości, jak na PS4 Pro: ostrzejsze i nieco bardziej wymagające.",
        "volumetric_rays": "Liczy światło wolumetryczne słońca, księżyca, reflektorów i latarek promieniami z kamery zamiast liniami gry: bez schodków w snopach, bez poświaty wokół postaci i prostokątów w otworach. To nie wygląd z PS4 i kosztuje trochę więcej GPU.",
        "extra_shadows": "Koktajle Mołotowa, płonące beczki, lampy naftowe i lampy warsztatowe rzucają cienie na postacie i scenerię. To nie wygląd z PS4, a w scenach z kilkoma takimi światłami może kosztować więcej GPU. Także w Opcje > PC SETTINGS w grze.",
        "vram": "Dla kart graficznych z 2 lub 3 GB. Zużywa mniej pamięci wideo: mniejsze rezerwy, stare tekstury zwalniane wcześniej, a gdy karta jest pełna, dane trafiają do pamięci systemowej zamiast zamykać grę. Automatycznie włącza się sam na kartach do 3 GB. Wybór 2-3 GB odznacza też cienie z PS4 Pro. Łącz z 1280x720 lub 1600x900 (albo upscalerem). Wczytuje też zapisane shadery dopiero, gdy gra ich potrzebuje, zamiast wszystkich przy starcie: dużo mniej RAM.",
        "aniso": "Utrzymuje ostre tekstury na powierzchniach widzianych pod kątem, np. podłogach, drogach i ścianach. Wyłączone: własne filtrowanie gry. 16x jest najostrzejsze i zużywa mało GPU na większości kart. Można to zmienić także w trakcie gry w Opcje > USTAWIENIA PC.",
        "texture_quality": "Niska przestaje wczytywać wersje tekstur w wysokiej rozdzielczości: bardziej rozmyte powierzchnie, około 200 MB mniej pamięci wideo i mniej odczytów z dysku. Pomaga kartom 2 GB i wolnym dyskom; tryb pamięci wideo sam jej nie włącza. Można to zmienić także w trakcie gry w Opcje > USTAWIENIA PC.",
        "detail_distance": "Jak daleko obiekty i postacie zachowują szczegółowe modele zamiast przełączać się na prostsze. 100%: odległość samej gry. Wyższa wartość sprawia, że odległa sceneria jest bardziej szczegółowa, ale kosztuje trochę FPS. Można to zmienić także w trakcie gry w Opcje > USTAWIENIA PC.",
    },
    "ru": {
        "upscaler": "Рисует сцену в меньшем размере и масштабирует её до экрана (FSR 3, DLSS на картах NVIDIA RTX, XeSS или TAA). Выкл.: родной размер.",
        "quality": "Насколько апскейлер сначала уменьшает сцену: Качество — немного, Ультра производительность — сильнее всего (больше FPS, меньше чёткости).",
        "vsync": "Синхронизация с частотой монитора: без разрывов изображения, но с чуть большей задержкой управления.",
        "ambient_half": "Рисует мягкие контактные тени (персонажи, транспорт, предметы) в половинном разрешении вместо четвертного: светлый ореол там, где ноги и колёса касаются земли, становится вдвое уже. Немного снижает производительность.",
        "quarter_depth": "Смешивает эти тени по глубине того пикселя, в котором они вычислены, а не самого дальнего: меньше светлых и тёмных ореолов по краям персонажей. Без заметной нагрузки.",
        "motion_blur": "Размытие движения в игре при повороте камеры и на быстрых объектах.",
        "light_options": "Тени PS4 Pro, объёмный свет лучами из камеры и дополнительные тени от огня и ламп. Все выключены по умолчанию.",
        "job_sleep": "Рабочие потоки игры засыпают, когда им нечего делать, вместо холостого вращения: меньше нагрузка на CPU и нагрев, та же производительность.",
        "profile": "Записывает профиль производительности для поиска проблем (примерно на 10% меньше FPS). Для игры оставьте выключенным.",
        "background_shaders": "Компилирует новые шейдеры в фоне: меньше подтормаживаний, но объект может появиться с небольшой задержкой. Выкл.: игра ждёт каждый шейдер.",
        "shader_prep": "При следующем запуске игры шейдеры всей игры сразу преобразуются на основе ваших собственных игровых файлов, а затем драйвер видеокарты их компилирует (на экране загрузки показано оставшееся время). Это занимает около 3–10 минут, дольше на медленных процессорах или жёстких дисках; один раз и снова после обновления драйвера видеокарты. Esc (или Круг / B на контроллере) пропускает этот процесс, и он продолжится при следующем запуске игры. Потом новые локации почти не останавливаются на компиляцию шейдеров. Выключено: каждый шейдер компилируется, когда игра впервые его использует.",
        "pro_shadows": "Тени от солнца и источников света в более высоком разрешении, как на PS4 Pro: чётче и немного тяжелее.",
        "volumetric_rays": "Считает объёмный свет солнца, луны, прожекторов и фонарей лучами из камеры вместо линий игры: без ступенек в лучах, без ореола вокруг персонажей и прямоугольников в проёмах. Это не вид PS4, и нагрузка на GPU немного выше.",
        "extra_shadows": "Коктейли Молотова, горящие бочки, керосиновые фонари и лампы на верстаках отбрасывают тени на персонажей и окружение. Это не вид PS4, и в сценах с несколькими такими источниками нагрузка на GPU может быть выше. Также в Настройки > PC SETTINGS в игре.",
        "vram": "Для видеокарт с 2 или 3 ГБ. Расходует меньше видеопамяти: меньшие резервы, старые текстуры выгружаются раньше, а когда память карты заполнена, данные уходят в системную память вместо закрытия игры. «Автоматически» включает режим сам на картах до 3 ГБ. Выбор 2-3 ГБ также снимает флажок теней PS4 Pro. Сочетайте с 1280x720 или 1600x900 (или с апскейлером). Также загружает сохранённые шейдеры только когда они нужны игре, а не все при запуске: намного меньше ОЗУ.",
        "aniso": "Делает текстуры четкими на поверхностях, которые видны под углом, например на полу, дорогах и стенах. Выкл.: фильтрация самой игры. 16x — самая четкая, и на большинстве видеокарт почти не нагружает GPU. Можно изменить и во время игры: Настройки > НАСТРОЙКИ ПК.",
        "texture_quality": "«Низкое» перестаёт загружать высококачественные версии текстур: поверхности становятся размытее, видеопамяти на около 200 МБ меньше и меньше обращений к диску. Помогает картам с 2 ГБ и медленным дискам; режим видеопамяти сам его не включает. Можно изменить и во время игры: Настройки > НАСТРОЙКИ ПК.",
        "detail_distance": "На каком расстоянии объекты и персонажи сохраняют детальные модели, а не переключаются на более простые. 100%: расстояние самой игры. Выше — дальний план детальнее, но немного снижает FPS. Можно изменить и во время игры: Настройки > НАСТРОЙКИ ПК.",
    },
    "ja": {
        "upscaler": "シーンを小さく描画して画面サイズに拡大します（FSR 3、NVIDIA RTXカードのDLSS、XeSS、またはTAA）。オフ：ネイティブサイズ。",
        "quality": "アップスケーラーが拡大前にシーンをどれだけ縮小するか：クオリティは少し、ウルトラパフォーマンスは最大（FPSは上がり、鮮明さは下がります）。",
        "vsync": "モニターのリフレッシュレートに同期します：ティアリングはなくなりますが、操作の遅延が少し増えます。",
        "ambient_half": "やわらかい接地影（キャラクター、車両、オブジェクト）を4分の1ではなく半分の解像度で描画します：足や車輪が地面に触れる部分の明るい輪郭の幅が半分になります。少し負荷が増えます。",
        "quarter_depth": "これらの影を、最も遠いピクセルではなく計算に使ったピクセルの深度で合成します：キャラクターの縁の明るい・暗い輪郭が減ります。負荷はほとんどありません。",
        "motion_blur": "カメラを回したときや速い物体に付くゲームのモーションブラー。",
        "light_options": "PS4 Proの影、カメラレイによるボリュームライト、火や照明による追加の影。すべてデフォルトでオフです。",
        "job_sleep": "ゲームのワーカースレッドが仕事のないときに空回りせず休止します：CPU使用率と発熱が減り、性能は変わりません。",
        "profile": "問題の診断用にパフォーマンスプロファイルを記録します（FPSが約10%低下）。プレイするときはオフにしてください。",
        "background_shaders": "新しいシェーダーをバックグラウンドでコンパイルします：カクつきは減りますが、オブジェクトの表示が少し遅れることがあります。オフ：ゲームが各シェーダーを待ちます。",
        "shader_prep": "次回ゲーム起動時に、お手元のゲームファイルから全ゲーム分のシェーダーを一括で変換し、その後グラフィックドライバーがコンパイルします（ロード画面に残り時間が表示されます）。初回は約3～10分かかり、CPUやハードディスクが遅い場合はさらに長くかかります。グラフィックドライバーを更新した後にも再度行われます。Esc（またはコントローラーの○ / B）でスキップでき、次回ゲーム起動時に続きから再開されます。その後は、新しいエリアでシェーダーをコンパイルするための停止がほとんどなくなります。オフ：各シェーダーは、ゲームが初めて使用するときにコンパイルされます。",
        "pro_shadows": "太陽や照明の影をPS4 Proと同じく高い解像度で描画します：よりシャープになり、少し重くなります。",
        "volumetric_rays": "太陽・月・投光器・懐中電灯のボリュームライトを、ゲームのラインではなくカメラからのレイで計算します：光の筋の段差、キャラクターの周りのハロー、開口部の四角形がなくなります。PS4の見た目とは異なり、GPU負荷が少し増えます。",
        "extra_shadows": "火炎瓶、燃えるドラム缶、灯油ランプ、作業台のライトがキャラクターと背景に影を落とします。PS4の見た目とは異なり、これらの光が複数ある場面ではGPU負荷が増えることがあります。ゲーム内のオプション > PC SETTINGSにもあります。",
        "vram": "2〜3 GBのグラフィックカード向けです。ビデオメモリの使用量を減らします：予約領域を小さくし、古いテクスチャを早めに解放し、カードがいっぱいになったらゲームを終了せずにデータをシステムメモリに置きます。「自動」は3 GB以下のカードで自動的にオンになります。2〜3 GBを選ぶとPS4 Proの影のチェックも外れます。1280x720か1600x900（またはアップスケーラー）と組み合わせてください。また、保存済みのシェーダーを起動時にすべてではなく、ゲームが必要としたときに読み込みます：RAMの使用量が大きく減ります。",
        "aniso": "床や道路、壁など斜めから見える面のテクスチャを鮮明に保ちます。オフ：ゲーム自身のフィルタリング。16xが最も鮮明で、多くのグラフィックカードでGPUへの負荷はわずかです。プレイ中も「オプション > PC設定」から変更できます。",
        "texture_quality": "「低」は高解像度版のテクスチャの読み込みをやめます：表面はぼやけ、ビデオメモリが約200 MB減り、ディスクの読み込みも減ります。2 GBのカードや遅いディスクに役立ちます。ビデオメモリモードでは自動的にオンになりません。プレイ中も「オプション > PC設定」から変更できます。",
        "detail_distance": "オブジェクトやキャラクターが、簡略版に切り替わらずに詳細なモデルを保つ距離です。100%：ゲーム標準の距離。上げると遠景がより詳細になり、FPSが少し下がります。プレイ中も「オプション > PC設定」から変更できます。",
    },
}
for _code, (_names, _info) in VSYNC_TEXT.items():
    INFO_TEXT[_code]["vsync"] = _info
# The PS4 system language the game sees (system_language in tlou.ini; tools/probe_tlou.py passes it
# as GOW3_LANGUAGE). The game starts in it and offers Korean and Chinese only with it (issue #156).
# {id: name}, in the game's own language names; English (US) is the default.
SYSTEM_LANGUAGES = {"1": "English", "2": "Français", "3": "Español (España)", "20": "Español (Latinoamérica)",
                    "4": "Deutsch", "5": "Italiano", "6": "Nederlands", "7": "Português (Portugal)",
                    "17": "Português (Brasil)", "8": "Русский", "16": "Polski", "0": "日本語", "9": "한국어",
                    "10": "中文 (繁體)", "12": "Suomi", "13": "Svenska", "14": "Dansk", "15": "Norsk",
                    "19": "Türkçe", "23": "Čeština", "25": "Ελληνικά"}
SYSTEM_LANGUAGE_TEXT = {
    "pt": ("Idioma do jogo", "O idioma em que o jogo começa; depois ele pode ser trocado no menu do jogo. Coreano e chinês só aparecem no menu com eles escolhidos aqui. Dublagens além de inglês, francês, espanhol latino e português do Brasil precisam do arquivo <idioma>-sp.psarc da versão de outra região em build/ps4/main/sound1/streams/speech; sem ele essa dublagem não aparece em Diálogo."),
    "en": ("Game language", "The language the game starts in; it can then be changed in the game's menu. Korean and Chinese appear in the menu only when chosen here. Dubs other than English, French, Latin American Spanish and Brazilian Portuguese need the <language>-sp.psarc file of another region's release in build/ps4/main/sound1/streams/speech; without it that dub is not offered under Dialogue."),
    "es": ("Idioma del juego", "El idioma en que empieza el juego; después se puede cambiar en el menú del juego. El coreano y el chino solo aparecen en el menú si se eligen aquí. Los doblajes distintos de inglés, francés, español latino y portugués de Brasil necesitan el archivo <idioma>-sp.psarc de la versión de otra región en build/ps4/main/sound1/streams/speech; sin él ese doblaje no aparece en Diálogo."),
    "fr": ("Langue du jeu", "La langue dans laquelle le jeu démarre ; elle peut ensuite être changée dans le menu du jeu. Le coréen et le chinois n'apparaissent dans le menu que s'ils sont choisis ici. Les doublages autres que l'anglais, le français, l'espagnol d'Amérique latine et le portugais du Brésil demandent le fichier <langue>-sp.psarc de la version d'une autre région dans build/ps4/main/sound1/streams/speech ; sans lui ce doublage n'est pas proposé dans Dialogue."),
    "de": ("Spielsprache", "Die Sprache, in der das Spiel startet; danach lässt sie sich im Spielmenü ändern. Koreanisch und Chinesisch erscheinen im Menü nur, wenn sie hier gewählt sind. Synchronisationen außer Englisch, Französisch, lateinamerikanischem Spanisch und brasilianischem Portugiesisch brauchen die Datei <sprache>-sp.psarc der Version einer anderen Region in build/ps4/main/sound1/streams/speech; ohne sie wird diese Synchronisation unter Dialog nicht angeboten."),
    "it": ("Lingua del gioco", "La lingua in cui parte il gioco; poi si può cambiare nel menu del gioco. Coreano e cinese compaiono nel menu solo se scelti qui. I doppiaggi diversi da inglese, francese, spagnolo latinoamericano e portoghese brasiliano richiedono il file <lingua>-sp.psarc della versione di un'altra regione in build/ps4/main/sound1/streams/speech; senza, quel doppiaggio non compare in Dialogo."),
    "pl": ("Język gry", "Język, w którym gra się uruchamia; potem można go zmienić w menu gry. Koreański i chiński pojawiają się w menu tylko wtedy, gdy wybrano je tutaj. Dubbingi inne niż angielski, francuski, hiszpański latynoamerykański i portugalski brazylijski wymagają pliku <język>-sp.psarc z wersji z innego regionu w build/ps4/main/sound1/streams/speech; bez niego ten dubbing nie pojawia się w Dialogach."),
    "ru": ("Язык игры", "Язык, на котором запускается игра; потом его можно сменить в меню игры. Корейский и китайский появляются в меню, только если выбраны здесь. Озвучки, кроме английской, французской, латиноамериканской испанской и бразильской португальской, требуют файла <язык>-sp.psarc из версии другого региона в build/ps4/main/sound1/streams/speech; без него эта озвучка не появляется в пункте «Диалоги»."),
    "ja": ("ゲームの言語", "ゲームが起動する言語です。あとでゲームのメニューから変更できます。韓国語と中国語は、ここで選んだときだけメニューに表示されます。英語、フランス語、中南米スペイン語、ブラジルポルトガル語以外の音声には、他の地域版の <言語>-sp.psarc を build/ps4/main/sound1/streams/speech に置く必要があります。ない場合、その音声は「会話」に表示されません。"),
}
for _code, (_label, _info) in SYSTEM_LANGUAGE_TEXT.items():
    TEXTS[_code]["system_language"] = _label
    INFO_TEXT.setdefault(_code, {})["system_language"] = _info
# Updates from the GitHub releases (launcher/updater.py): {} is the version, then the size in MB.
UPDATE_KEYS = "update_button update_available update_confirm update_downloading update_installing update_failed update_close_game".split()
UPDATE_TABLE = {
    "pt": ["ATUALIZAR PARA {}", "Versão {} disponível. Saves e configurações são mantidos.",
           "Instalar a versão {} (download de {} MB)?\n\nSaves, configurações e o cache de shaders são mantidos. "
           "O launcher fecha, instala a atualização e abre de novo.",
           "Baixando a atualização... {}", "Instalando a atualização...",
           "Não foi possível atualizar. A versão instalada continua a mesma.\n\n{}", "Feche o jogo antes de atualizar."],
    "en": ["UPDATE TO {}", "Version {} is available. Saves and settings are kept.",
           "Install version {} ({} MB download)?\n\nSaves, settings and the shader cache are kept. "
           "The launcher closes, installs the update and opens again.",
           "Downloading the update... {}", "Installing the update...",
           "The update could not be installed. The installed version is unchanged.\n\n{}", "Close the game before updating."],
    "es": ["ACTUALIZAR A {}", "Versión {} disponible. Se conservan partidas y ajustes.",
           "¿Instalar la versión {} (descarga de {} MB)?\n\nSe conservan las partidas, los ajustes y la caché de shaders. "
           "El launcher se cierra, instala la actualización y se abre de nuevo.",
           "Descargando la actualización... {}", "Instalando la actualización...",
           "No se pudo actualizar. La versión instalada no cambia.\n\n{}", "Cierra el juego antes de actualizar."],
    "fr": ["METTRE À JOUR EN {}", "Version {} disponible. Sauvegardes et réglages conservés.",
           "Installer la version {} (téléchargement de {} Mo) ?\n\nLes sauvegardes, les réglages et le cache des shaders "
           "sont conservés. Le launcher se ferme, installe la mise à jour et se rouvre.",
           "Téléchargement de la mise à jour... {}", "Installation de la mise à jour...",
           "La mise à jour n'a pas pu être installée. La version installée reste inchangée.\n\n{}",
           "Fermez le jeu avant la mise à jour."],
    "de": ["AUF {} AKTUALISIEREN", "Version {} ist verfügbar. Spielstände und Einstellungen bleiben erhalten.",
           "Version {} installieren ({} MB Download)?\n\nSpielstände, Einstellungen und der Shader-Cache bleiben erhalten. "
           "Der Launcher schließt sich, installiert das Update und startet neu.",
           "Update wird heruntergeladen... {}", "Update wird installiert...",
           "Das Update konnte nicht installiert werden. Die installierte Version bleibt unverändert.\n\n{}",
           "Schließe das Spiel vor dem Update."],
    "it": ["AGGIORNA A {}", "Versione {} disponibile. Salvataggi e impostazioni vengono mantenuti.",
           "Installare la versione {} (download di {} MB)?\n\nSalvataggi, impostazioni e cache degli shader vengono "
           "mantenuti. Il launcher si chiude, installa l'aggiornamento e si riapre.",
           "Download dell'aggiornamento... {}", "Installazione dell'aggiornamento...",
           "Impossibile installare l'aggiornamento. La versione installata non cambia.\n\n{}",
           "Chiudi il gioco prima di aggiornare."],
    "pl": ["AKTUALIZUJ DO {}", "Dostępna wersja {}. Zapisy i ustawienia zostaną zachowane.",
           "Zainstalować wersję {} (pobieranie {} MB)?\n\nZapisy, ustawienia i pamięć podręczna shaderów zostaną "
           "zachowane. Launcher zamknie się, zainstaluje aktualizację i uruchomi ponownie.",
           "Pobieranie aktualizacji... {}", "Instalowanie aktualizacji...",
           "Nie udało się zainstalować aktualizacji. Zainstalowana wersja się nie zmienia.\n\n{}",
           "Zamknij grę przed aktualizacją."],
    "ru": ["ОБНОВИТЬ ДО {}", "Доступна версия {}. Сохранения и настройки останутся.",
           "Установить версию {} (загрузка {} МБ)?\n\nСохранения, настройки и кэш шейдеров останутся. "
           "Лаунчер закроется, установит обновление и откроется снова.",
           "Загрузка обновления... {}", "Установка обновления...",
           "Не удалось установить обновление. Установленная версия не изменилась.\n\n{}",
           "Закройте игру перед обновлением."],
    "ja": ["{} に更新", "バージョン {} が利用可能です。セーブと設定は保持されます。",
           "バージョン {} をインストールしますか?({} MB のダウンロード)\n\nセーブ、設定、シェーダーキャッシュは保持されます。"
           "ランチャーは閉じてアップデートをインストールし、再び開きます。",
           "アップデートをダウンロード中... {}", "アップデートをインストール中...",
           "アップデートをインストールできませんでした。インストール済みのバージョンは変わりません。\n\n{}",
           "アップデートの前にゲームを閉じてください。"],
}
for _code, _values in UPDATE_TABLE.items():
    TEXTS[_code].update(zip(UPDATE_KEYS, _values))
# Shown on PLAY (which then stops) when the update was merged into the game folder but its eboot.bin is still 1.00's
# (tools/probe_tlou.py merged_with_base_executable); {} is the game folder's name.
MERGED_TEXT = {
    "pt": "Os arquivos da atualização 1.11 foram mesclados nesta pasta, mas o eboot.bin ainda é o da versão 1.00, "
          "e o port só roda o executável da 1.11.\n\nCopie eboot.bin, sce_module e sce_sys da atualização por cima "
          "dos do jogo (substituindo os arquivos), ou deixe a atualização numa pasta própria ao lado do jogo ({}-patch).",
    "en": "Update 1.11's files were merged into this folder, but its eboot.bin is still version 1.00's, and the port "
          "only runs 1.11's executable.\n\nCopy the update's eboot.bin, sce_module and sce_sys over the game's "
          "(replacing the files), or keep the update in its own folder next to the game ({}-patch).",
    "es": "Los archivos de la actualización 1.11 se combinaron en esta carpeta, pero su eboot.bin sigue siendo el de "
          "la versión 1.00, y el port solo ejecuta el de la 1.11.\n\nCopia eboot.bin, sce_module y sce_sys de la "
          "actualización sobre los del juego (reemplazando los archivos), o deja la actualización en su propia "
          "carpeta junto al juego ({}-patch).",
    "fr": "Les fichiers de la mise à jour 1.11 ont été fusionnés dans ce dossier, mais son eboot.bin est toujours "
          "celui de la version 1.00, et le port n'exécute que celui de la 1.11.\n\nCopiez eboot.bin, sce_module et "
          "sce_sys de la mise à jour par-dessus ceux du jeu (en remplaçant les fichiers), ou gardez la mise à jour "
          "dans son propre dossier à côté du jeu ({}-patch).",
    "de": "Die Dateien von Update 1.11 wurden in diesen Ordner kopiert, aber die eboot.bin ist noch die von Version "
          "1.00, und der Port startet nur die von 1.11.\n\nKopiere eboot.bin, sce_module und sce_sys des Updates "
          "über die des Spiels (Dateien ersetzen) oder lege das Update in einen eigenen Ordner neben dem Spiel "
          "({}-patch).",
    "it": "I file dell'aggiornamento 1.11 sono stati uniti in questa cartella, ma il suo eboot.bin è ancora quello "
          "della versione 1.00, e il port avvia solo quello della 1.11.\n\nCopia eboot.bin, sce_module e sce_sys "
          "dell'aggiornamento sopra quelli del gioco (sostituendo i file), oppure tieni l'aggiornamento in una "
          "cartella a parte accanto al gioco ({}-patch).",
    "pl": "Pliki aktualizacji 1.11 zostały scalone z tym folderem, ale jego eboot.bin to nadal wersja 1.00, a port "
          "uruchamia tylko plik z 1.11.\n\nSkopiuj eboot.bin, sce_module i sce_sys z aktualizacji na pliki gry "
          "(zastępując je) albo trzymaj aktualizację w osobnym folderze obok gry ({}-patch).",
    "ru": "Файлы обновления 1.11 объединены с этой папкой, но eboot.bin в ней всё ещё от версии 1.00, а порт "
          "запускает только файл версии 1.11.\n\nСкопируйте eboot.bin, sce_module и sce_sys из обновления поверх "
          "файлов игры (с заменой) или держите обновление в отдельной папке рядом с игрой ({}-patch).",
    "ja": "このフォルダーにはアップデート 1.11 のファイルが統合されていますが、eboot.bin はまだバージョン 1.00 のもので、"
          "移植版は 1.11 の実行ファイルでしか動きません。\n\nアップデートの eboot.bin、sce_module、sce_sys をゲームの"
          "ものに上書きコピーするか、アップデートをゲームの隣の専用フォルダー({}-patch)に置いてください。",
}
for _code, _value in MERGED_TEXT.items():
    TEXTS[_code]["merged_old_exe"] = _value


def merged_with_base_executable(game):
    """tools/probe_tlou.py's check; False when it can't be loaded."""
    try:
        return tool("probe_tlou").merged_with_base_executable(Path(game))
    except Exception:
        return False


# Under the game folder (Folders window): green when the game's executable is 1.11's or update 1.11 is
# next to it (or chosen), red otherwise.
GAME_UPDATE_KEYS = ("game_update_found", "game_update_missing")
GAME_UPDATE_TEXT = {
    "pt": ["Jogo com atualização v1.11 achada",
           "O executável do jogo não tem a atualização v1.11, e nenhuma pasta com a atualização foi achada ao lado"],
    "en": ["Game with update v1.11 found",
           "The game's executable does not have update v1.11, and no folder with the update was found next to it"],
    "es": ["Juego con actualización v1.11 encontrado",
           "El ejecutable del juego no tiene la actualización v1.11, y no se encontró ninguna carpeta con la "
           "actualización junto a él"],
    "fr": ["Jeu avec mise à jour v1.11 trouvé",
           "L'exécutable du jeu n'a pas la mise à jour v1.11, et aucun dossier contenant la mise à jour n'a été "
           "trouvé à côté"],
    "de": ["Spiel mit Update v1.11 gefunden",
           "Die ausführbare Datei des Spiels hat nicht das Update v1.11, und daneben wurde kein Ordner mit dem "
           "Update gefunden"],
    "it": ["Gioco con aggiornamento v1.11 trovato",
           "L'eseguibile del gioco non ha l'aggiornamento v1.11, e accanto non è stata trovata nessuna cartella "
           "con l'aggiornamento"],
    "pl": ["Znaleziono grę z aktualizacją v1.11",
           "Plik wykonywalny gry nie ma aktualizacji v1.11, a obok nie znaleziono folderu z aktualizacją"],
    "ru": ["Игра с обновлением v1.11 найдена",
           "В исполняемом файле игры нет обновления v1.11, и рядом не найдено папки с обновлением"],
    "ja": ["アップデート v1.11 付きのゲームが見つかりました",
           "ゲームの実行ファイルにはアップデート v1.11 がなく、隣にアップデートのフォルダーも見つかりませんでした"],
}
for _code, _values in GAME_UPDATE_TEXT.items():
    TEXTS[_code].update(zip(GAME_UPDATE_KEYS, _values))


def tool(name):
    """A module of tools/ (probe_tlou, install_update)."""
    sys.path.insert(0, str(ROOT / "tools"))
    try:
        return __import__(name)
    finally:
        sys.path.pop(0)


def sfo_values(path):
    """The entries of a param.sfo (strings and integers); tools/install_update.py's reader, kept here
    because the release package does not ship that tool."""
    data = Path(path).read_bytes()
    magic, _, keys, values, count = struct.unpack_from("<IIIII", data)
    if magic != 0x46535000:
        raise ValueError("not a param.sfo")
    found = {}
    for i in range(count):
        key_at, kind, length, _, value_at = struct.unpack_from("<HHIII", data, 20 + i * 16)
        key = data[keys + key_at:data.index(bytes(1), keys + key_at)].decode("ascii", "replace")
        raw = data[values + value_at:values + value_at + length]
        found[key] = struct.unpack("<I", raw[:4])[0] if kind == 0x0404 else             raw.rstrip(bytes(1)).decode("utf-8", "replace")
    return found


def base_executable(eboot):
    """True when `eboot` is version 1.00's executable: it imports sceRemoteplayGetConnectionStatus
    (NID g3PNjYKWqnQ), which 1.11's no longer does (tools/probe_tlou.py base_executable)."""
    try:
        with open(eboot, "rb") as f:
            tail = b""
            while chunk := f.read(1 << 22):
                if b"g3PNjYKWqnQ" in tail + chunk:
                    return True
                tail = chunk[-10:]
    except OSError:
        pass
    return False


def update_root(folder):
    """`folder`'s uroot or `folder` itself, the first holding eboot.bin and sce_sys/param.sfo; None otherwise."""
    folder = Path(folder)
    return next((candidate for candidate in (folder / "uroot", folder)
                 if (candidate / "eboot.bin").is_file() and (candidate / "sce_sys/param.sfo").is_file()), None)


def check_update_folder(folder, game):
    """(update folder, None) when `folder` (or its uroot) holds update 1.11 of the game in `game`,
    else (None, (text key, values))."""
    root = update_root(folder)
    if root is None:
        return None, ("update_no_files",)
    try:
        if root.resolve() == Path(game).resolve():
            return None, ("update_is_game",)
        update = sfo_values(root / "sce_sys/param.sfo")
        base = sfo_values(Path(game) / "sce_sys/param.sfo") if (Path(game) / "sce_sys/param.sfo").is_file() else {}
    except Exception:
        return None, ("update_no_files",)
    if update.get("CATEGORY") != "gp":
        return None, ("update_not_update",)
    if base.get("TITLE_ID") and update.get("TITLE_ID") != base.get("TITLE_ID"):
        return None, ("update_other_game", update.get("TITLE_ID", "?"), base["TITLE_ID"])
    if update.get("APP_VER") != "01.11":
        return None, ("update_version", update.get("APP_VER", "?"))
    return root, None


def found_update(game):
    """The update tools/probe_tlou.py finds next to the game folder without a chosen one (the folder
    or its uroot, as a PKG extracts it), or None."""
    game = Path(game)
    return next(filter(None, (update_root(game.parent / (game.name + s)) for s in ("-patch", "-update"))), None)


def game_has_update(folders):
    """True when the game folder's own eboot.bin is 1.11's (the update merged in), or when the update
    folder next to it holds update 1.11 of this game."""
    game = game_folder(folders)
    eboot = game / "eboot.bin"
    if eboot.is_file() and not base_executable(eboot):
        return True
    update = found_update(game)
    return update is not None and check_update_folder(update, game)[1] is None

BG, PANEL, TEXT, MUTED, ACCENT, ACCENT_HOT = "#090909", "#141414", "#ece9e2", "#8f8f88", "#c8862a", "#e4a23f"
DISABLED, ERROR, OK = "#2b2b2b", "#e06c5a", "#6cc070"


def read_ini(path=None):
    """{key: value} of the settings file; {} when it does not exist yet."""
    path = path or INI
    values = {}
    if path.is_file():
        for line in path.read_text(encoding="utf-8", errors="replace").splitlines():
            if "=" in line and not line.lstrip().startswith("#"):
                key, value = line.split("=", 1)
                values[key.strip()] = value.strip()
    return values


def write_ini(changes, path=None):
    """Sets these keys in place; every other line, comments included, stays as it is."""
    path = path or INI
    lines = path.read_text(encoding="utf-8", errors="replace").splitlines() if path.is_file() else []
    left = dict(changes)
    for i, line in enumerate(lines):
        key = line.split("=", 1)[0].strip()
        if "=" in line and not line.lstrip().startswith("#") and key in left:
            lines[i] = f"{key}={left.pop(key)}"
    lines += [f"{key}={value}" for key, value in left.items()]
    path.parent.mkdir(parents=True, exist_ok=True)
    temporary = path.with_name(path.name + ".tmp")
    temporary.write_text("\n".join(lines) + "\n", encoding="utf-8", newline="\n")
    os.replace(temporary, path)


def read_controls(ini):
    """{action: [(kind, name) or None] * CONTROL_SLOTS}: the defaults with the file's maps applied as
    runtime_pad.c applies them (an action's first entry in a map replaces its sources of that kind)."""
    bindings = {action: list(sources) for action, sources in DEFAULT_CONTROLS.items()}
    keys_only = {action for _, rows in CONTROLS for action, _, only in rows if only}
    for kind, spec in (("key", ini.get("key_map", "")), ("mouse", ini.get("mouse_map", ""))):
        replaced = set()
        for entry in spec.split(","):
            if "=" not in entry:
                continue
            action, name = (part.strip() for part in entry.split("=", 1))
            action = "touchpad_left" if action.lower() == "touchpad" else action.lower()
            if kind == "mouse":
                name = name.lower()
            if action not in bindings or (kind == "mouse" and (action in keys_only or name and name not in MOUSE_NAMES)):
                continue
            if action not in replaced:
                replaced.add(action)
                bindings[action] = [s for s in bindings[action] if s[0] != kind]
            if name:
                bindings[action].append((kind, name))
    return {action: (sources + [None] * CONTROL_SLOTS)[:CONTROL_SLOTS] for action, sources in bindings.items()}


def control_maps(bindings):
    """The key_map and mouse_map values of these bindings: complete, every action listed ("id=" for
    none), like the in-game menu writes them."""
    keys_only = {action for _, rows in CONTROLS for action, _, only in rows if only}
    keys, mouse = [], []
    for action, sources in bindings.items():
        names = {kind: [s[1] for s in sources if s and s[0] == kind] for kind in ("key", "mouse")}
        keys += [f"{action}={name}" for name in names["key"]] or [f"{action}="]
        if action not in keys_only:
            mouse += [f"{action}={name}" for name in names["mouse"]] or [f"{action}="]
    return ",".join(keys), ",".join(mouse)


def _linux_backend():
    """Which window system the launcher's Tk runs on, 'x11' or 'wayland'. It only decides how
    Tk's event.keycode is numbered: X11 key codes are Linux input key codes plus 8."""
    if os.environ.get("WAYLAND_DISPLAY") and not os.environ.get("DISPLAY"):
        return "wayland"
    return "x11"


def _linux_key_name(keysym, keycode):
    """The SDL name of a Linux key Tk reported: the name the game's SDL3 driver assigns to the
    physical key, so a bind made here works in game and matches a bind made on Windows.

    Tk reports the character a key types and the X keysym name for the rest, both of which
    depend on the keyboard layout; the game's SDL3 X11/Wayland drivers instead number keys by
    hardware key code (event.keycode) through SDL3's xfree86_scancode_table2. The launcher
    follows that: the physical position names the keys that type a character, the keysym names
    the rest, and when the two disagree the keysym wins for non-character keys, exactly as
    SDL3's X11_InitKeyboard does - dead keys, accents and ISO/AZERTY boards included.
    """
    if not isinstance(keysym, str):
        return None
    sym = None if len(keysym) == 1 else LINUX_KEYSYM_NAMES.get(keysym)
    pos = None
    if isinstance(keycode, int):
        code = keycode - 8 if _linux_backend() == "x11" else keycode
        pos = LINUX_XFREE86_2.get(code)
    if pos is None:
        return sym if sym is not None else LINUX_CHAR_NAMES.get(keysym)
    if sym is None or sym == pos:
        return pos
    # Position and keysym disagree: SDL3 keeps the position for character keys (and for the
    # fixed modifier keys) and follows the keysym for the other non-character keys.
    if sym not in LINUX_CHAR_SC and sym not in ("Escape", "CapsLock", "Numlock", "Left Shift",
                                                "Right Shift", "Left Ctrl", "Right Ctrl",
                                                "Left Alt", "Right Alt", "Left GUI", "Right GUI"):
        return sym
    return pos


def key_from_event(keysym, keycode):
    """The SDL name of a key Tk reported (keycode: the Windows virtual key on Windows, the X11
    or Wayland key code on Linux); None if unknown."""
    if keysym in KEYSYM_NAMES:
        return KEYSYM_NAMES[keysym]
    if sys.platform == "win32":
        try:
            scan = ctypes.windll.user32.MapVirtualKeyW(keycode, 0)   # MAPVK_VK_TO_VSC
        except (AttributeError, OSError):
            return None
        return SCAN_NAMES.get(scan)
    return _linux_key_name(keysym, keycode)


def key_label(name):
    """A key's text in Portuguese (translated by the caller): the character the player's keyboard
    layout has at that place for letters, digits and signs, else the SDL name."""
    if name in KEY_LABELS:
        return KEY_LABELS[name]
    scan = next((s for s, n in SCAN_NAMES.items() if n.lower() == name.lower()), None)
    if scan is not None and len(SCAN_NAMES[scan]) == 1:
        try:
            user32 = ctypes.windll.user32
            char = user32.MapVirtualKeyW(user32.MapVirtualKeyW(scan, 1), 2) & 0x7FFF   # VSC_TO_VK, VK_TO_CHAR
            if char > 32:
                return chr(char).upper()
        except (AttributeError, OSError):
            pass
    return name.upper() if len(name) == 1 else name


def read_switches(path=None):
    path = path or SWITCHES
    values = dict(DEFAULT_SWITCHES)
    try:
        for k, v in json.loads(path.read_text(encoding="utf-8")).items():
            if k == "low_vram":
                values[k] = v if v in LOW_VRAM.values() else "auto"
            elif k in DEFAULT_SWITCHES:
                values[k] = bool(v)
    except (OSError, ValueError):
        pass
    return values


def read_overrides(path=None):
    """The debug menu's startup options that differ from their defaults: {variable: value}."""
    known = {option[1]: option[2:4] for _, options in STARTUP for option in options}
    try:
        saved = json.loads((path or SWITCHES).read_text(encoding="utf-8")).get("overrides", {})
    except (OSError, ValueError, AttributeError):
        return {}
    return {k: v for k, v in saved.items() if k in known and v in known[k]}


def read_ui_language(path=None):
    try:
        saved = json.loads((path or SWITCHES).read_text(encoding="utf-8")).get("ui_language")
    except (OSError, ValueError, AttributeError):
        return DEFAULT_LANGUAGE
    return saved if saved in TEXTS else DEFAULT_LANGUAGE


def read_folders(path=None):
    """{key: folder} chosen in the launcher; a missing or empty one is the default."""
    try:
        saved = json.loads((path or SWITCHES).read_text(encoding="utf-8")).get("folders", {})
    except (OSError, ValueError, AttributeError):
        return {}
    return {k: v for k, v in saved.items() if k in FOLDERS and isinstance(v, str) and v} if isinstance(saved, dict) else {}


def game_folder(folders):
    return Path(folders.get("game") or GAME)


def game_command(python, folders, seconds=0):
    """The probe's command line; a default folder is not passed (--saves also changes what it records)."""
    command = [python, "tools/probe_tlou.py", "--boot", "--seconds", str(seconds)]
    if folders.get("game"):
        command += ["--game", folders["game"]]
    if folders.get("saves"):
        command += ["--saves", folders["saves"]]
    return command


def load_art(width, height, game=None):
    """The dump's key art, covering width x height and kept to its right edge; None without it."""
    folder = Path(game or GAME)
    path = next((folder / p for p in ART if (folder / p).is_file()), None)
    if path is None:
        return None
    try:
        from PIL import Image, ImageTk
        image = Image.open(path).convert("RGB")
        scale = max(width / image.width, height / image.height)
        image = image.resize((round(image.width * scale), round(image.height * scale)), Image.LANCZOS)
        left, top = image.width - width, (image.height - height) // 2
        return ImageTk.PhotoImage(image.crop((left, top, left + width, top + height)))
    except ImportError:
        return tk.PhotoImage(file=str(path)).zoom(2).subsample(3)   # 1920x1080 -> 1280x720
    except (OSError, ValueError):
        return None


def starter_exe():
    """TLOU Launcher.exe: at the top of a package, beside this file in the repository."""
    return next((p for p in (ROOT / "TLOU Launcher.exe", HERE / "TLOU Launcher.exe") if p.is_file()), None)

def game_exe():
    """TLOU Game.exe: at the top of a package, beside this file in the repository."""
    return next((p for p in (ROOT / "TLOU Game.exe", HERE / "TLOU Game.exe") if p.is_file()), None)

def make_game_ico(game, destination):
    """The dump's icon as an .ico for the shortcut; False without the picture or Pillow."""
    picture = Path(game) / GAME_ICON
    if not picture.is_file():
        return False
    try:
        from PIL import Image
        destination.parent.mkdir(parents=True, exist_ok=True)
        Image.open(picture).convert("RGBA").save(destination, sizes=[(16, 16), (32, 32), (48, 48), (64, 64), (128, 128), (256, 256)])
    except (ImportError, OSError, ValueError):
        return False
    return True


def make_shortcut(link, target, icon):
    """A Windows shortcut through the shell's own COM object: the paths go by environment."""
    command = ("$s = (New-Object -ComObject WScript.Shell).CreateShortcut($env:TLOU_LINK); $s.TargetPath = $env:TLOU_TARGET; "
               "$s.WorkingDirectory = $env:TLOU_DIR; $s.IconLocation = $env:TLOU_ICON; $s.Save()")
    env = dict(os.environ, TLOU_LINK=str(link), TLOU_TARGET=str(target), TLOU_DIR=str(Path(target).parent), TLOU_ICON=str(icon))
    try:
        return subprocess.run(["powershell", "-NoProfile", "-NonInteractive", "-Command", command], env=env, timeout=30,
                              capture_output=True, creationflags=0x08000000).returncode == 0
    except (OSError, subprocess.SubprocessError):
        return False


def game_shortcut(game):
    """In a package, whose exe has no icon: a shortcut beside it with the icon of the player's game."""
    launcher_exe = starter_exe()
    g_exe = game_exe()

    if (launcher_exe is None or ICON.is_file()) or (g_exe is None or ICON.is_file()):
        return False
    ico = USER / "game-icon.ico"
    return make_game_ico(game, ico) and make_shortcut(launcher_exe.with_name("The Last of Us Remastered Launcher.lnk"), launcher_exe, ico) and make_shortcut(g_exe.with_name("The Last of Us Remastered.lnk"), g_exe, ico)


def toggle_mask(disabled):
    return sum(set(disabled))


def write_toggles(mask, path=None):
    """Writes the live toggles for the running game (read every 250 ms)."""
    path = path or TOGGLE_FILE
    temporary = path.with_name(path.name + ".tmp")
    temporary.write_text(str(mask), encoding="ascii")
    os.replace(temporary, path)


def game_env(switches, base=None, overrides=None, folders=None):
    """The environment of a run with these switches."""
    env = dict(os.environ if base is None else base)
    overrides = overrides or {}
    env.update(overrides)
    # This host's game build runs at the wrong speed with the monotonic fallback;
    # preserve the calibrated native clock unless Startup explicitly disables it.
    env["GOW3_NATIVE_TSC"] = overrides.get("GOW3_NATIVE_TSC", "1")
    env["GOW3_GUEST_PRIORITY"] = overrides.get("GOW3_GUEST_PRIORITY", "1")
    if folders and folders.get("cache"):
        env["GOW3_GPU_CACHE_DIR"] = folders["cache"]
    env["TLOU_JOB_SLEEP"] = "1" if switches["job_sleep"] else "0"
    env["TLOU_PRO_SHADOWS"] = "1" if switches["pro_shadows"] else "0"
    env["TLOU_AMBIENT_SHADOWS"] = "half" if switches.get("ambient_half", True) else "quarter"
    env["GOW3_QUARTER_DEPTH"] = "1" if switches.get("quarter_depth", True) else "0"
    env["GOW3_VOLUMETRIC_RAYS"] = "1" if switches.get("volumetric_rays", False) else "0"
    # The whole-game shader list (gow3_pc/shaders) translated at a cache's first start, 1-3 min.
    env["GOW3_SHADER_PREP"] = "1" if switches.get("shader_prep", False) else "0"
    env["GOW3_LOW_VRAM"] = {"on": "1", "off": "0"}.get(switches.get("low_vram", "auto"), "auto")
    if switches["background_shaders"]:
        # Draws are skipped while their pipeline compiles: it pauses less. It flashed white and
        # crashed the game on 22 Oct 2026 and this switch turns it off if that comes back.
        env["GOW3_ASYNC_SHADERS"] = "1"
        env["GOW3_ASYNC_SHADERS_LOCKED"] = "0"
    if switches["profile"]:
        env.update(PROFILE_ENV)
    return env


# The game's shader and pipeline caches in the cache folder: <serial> (shaders and pipeline
# binaries), <serial>.gpu-<n> (another GPU's, kept aside) and <serial>.zip (archived mode). Only
# these are cleared, never the rest of a folder the player chose.
CACHE_SERIAL = "CUSA00552"


def cache_entries(folder):
    try:
        return sorted(p for p in Path(folder).iterdir()
                      if p.name == CACHE_SERIAL or p.name.startswith(CACHE_SERIAL + "."))
    except OSError:
        return []


def recycle(paths):
    """Moves the paths to the Recycle Bin (SHFileOperationW, FO_DELETE with FOF_ALLOWUNDO): never a
    permanent delete. True when it worked."""
    if not paths:
        return True
    if sys.platform != "win32":
        # The desktop's trash (gio, freedesktop.org Trash spec) when there is one; without it
        # these are deleted, as they are the player's regenerable shader and pipeline caches.
        import shutil

        gio = shutil.which("gio")
        if gio:
            try:
                if subprocess.run([gio, "trash", "--", *map(str, paths)], capture_output=True).returncode == 0:
                    return True
            except OSError:
                pass
        for path in paths:
            if not Path(path).exists():
                continue   # already in the trash (gio moved part of the list)
            try:
                if Path(path).is_dir():
                    shutil.rmtree(path)
                else:
                    Path(path).unlink()
            except OSError:
                return False
        return True
    from ctypes import wintypes

    class SHFILEOPSTRUCTW(ctypes.Structure):
        _fields_ = [("hwnd", wintypes.HWND), ("wFunc", wintypes.UINT), ("pFrom", wintypes.LPCWSTR),
                    ("pTo", wintypes.LPCWSTR), ("fFlags", ctypes.c_ushort), ("fAnyOperationsAborted", wintypes.BOOL),
                    ("hNameMappings", ctypes.c_void_p), ("lpszProgressTitle", wintypes.LPCWSTR)]

    fo_delete, fof_silent, fof_noconfirmation, fof_allowundo, fof_noerrorui = 3, 0x4, 0x10, 0x40, 0x400
    files = "".join(str(Path(p).resolve()) + "\0" for p in paths) + "\0"
    op = SHFILEOPSTRUCTW(None, fo_delete, files, None,
                         fof_silent | fof_noconfirmation | fof_allowundo | fof_noerrorui, False, None, None)
    result = ctypes.windll.shell32.SHFileOperationW(ctypes.byref(op))
    return result == 0 and not op.fAnyOperationsAborted and not any(Path(p).exists() for p in paths)


def python_exe():
    """python.exe beside this interpreter (pythonw has no output for the scripts it runs)."""
    candidate = Path(sys.executable).with_name("python.exe")
    return str(candidate if candidate.is_file() else sys.executable)


def game_running():
    if sys.platform == "win32":
        no_window = 0x08000000
        try:
            out = subprocess.run(["tasklist", "/FI", "IMAGENAME eq gow3-probe.exe", "/NH"], capture_output=True,
                                 text=True, errors="replace", creationflags=no_window).stdout
        except OSError:
            return False
        return "gow3-probe" in out
    try:
        return subprocess.run(["pgrep", "-f", "gow3-probe"], capture_output=True).returncode == 0
    except OSError:
        return False


def key_for(options, value, fallback):
    return next((label for label, v in options.items() if v == value), fallback)


# The Controller tab reads the controller with the game's own SDL3 (gow3_pc/out in a Windows
# package, MSYS2's CLANG64 in a Windows source tree, the distro's on Linux), and only while the tab is shown.
SDL_INIT_GAMEPAD = 0x2000
# SDL_GamepadButton 0..14 (south east west north back guide start, sticks, shoulders, d-pad) and 20.
SDL_BUTTONS = ("cross", "circle", "square", "triangle", "share", "ps", "options", "l3", "r3", "l1", "r1",
               "up", "down", "left", "right")
SDL_TOUCHPAD, SDL_MISC1 = 20, 15   # MISC1: Share/Capture on Xbox Series pads, the game's shake


def sdl_candidates():
    yield ROOT / "gow3_pc/out/SDL3.dll"
    yield Path(os.environ.get("MSYS2_ROOT", "C:/msys64")) / "clang64/bin/SDL3.dll"
    if sys.platform != "win32":
        # The distro's SDL3: the Linux package does not ship it (it is the distro's, documented in
        # licenses/THIRD-PARTY.txt), so it is the loader's name resolved against the system.
        yield "libSDL3.so.0"


class PadReader:
    """The first connected controller through SDL3. ready is False without the library (SDL3.dll
    on Windows, the distro's libSDL3.so.0 on Linux)."""
    sdl = None

    @classmethod
    def library(cls):
        if cls.sdl is None:
            cls.sdl = False
            for path in sdl_candidates():
                if not Path(path).is_file() and sys.platform == "win32":
                    continue
                try:
                    sdl = ctypes.CDLL(str(path))
                except OSError:
                    continue
                c = ctypes
                for name, result, arguments in (
                        ("SDL_SetHint", c.c_bool, [c.c_char_p, c.c_char_p]),
                        ("SDL_InitSubSystem", c.c_bool, [c.c_uint32]), ("SDL_QuitSubSystem", None, [c.c_uint32]),
                        ("SDL_GetGamepads", c.POINTER(c.c_uint32), [c.POINTER(c.c_int)]), ("SDL_free", None, [c.c_void_p]),
                        ("SDL_OpenGamepad", c.c_void_p, [c.c_uint32]), ("SDL_CloseGamepad", None, [c.c_void_p]),
                        ("SDL_GamepadConnected", c.c_bool, [c.c_void_p]), ("SDL_GetGamepadName", c.c_char_p, [c.c_void_p]),
                        ("SDL_UpdateGamepads", None, []), ("SDL_FlushEvents", None, [c.c_uint32, c.c_uint32]),
                        ("SDL_GetGamepadButton", c.c_bool, [c.c_void_p, c.c_int]),
                        ("SDL_GetGamepadAxis", c.c_int16, [c.c_void_p, c.c_int]),
                        ("SDL_RumbleGamepad", c.c_bool, [c.c_void_p, c.c_uint16, c.c_uint16, c.c_uint32]),
                        # The accelerometer (shakes: ShakeDetector, as runtime_pad.c).
                        ("SDL_GamepadHasSensor", c.c_bool, [c.c_void_p, c.c_int]),
                        ("SDL_GamepadSensorEnabled", c.c_bool, [c.c_void_p, c.c_int]),
                        ("SDL_SetGamepadSensorEnabled", c.c_bool, [c.c_void_p, c.c_int, c.c_bool]),
                        ("SDL_GetGamepadSensorData", c.c_bool, [c.c_void_p, c.c_int, c.POINTER(c.c_float), c.c_int]),
                        # Raw joysticks (JoystickReader: the DirectInput remap window).
                        ("SDL_GetJoysticks", c.POINTER(c.c_uint32), [c.POINTER(c.c_int)]),
                        ("SDL_IsGamepad", c.c_bool, [c.c_uint32]),
                        ("SDL_OpenJoystick", c.c_void_p, [c.c_uint32]), ("SDL_CloseJoystick", None, [c.c_void_p]),
                        ("SDL_JoystickConnected", c.c_bool, [c.c_void_p]),
                        ("SDL_GetJoystickID", c.c_uint32, [c.c_void_p]),
                        ("SDL_GetJoystickName", c.c_char_p, [c.c_void_p]),
                        ("SDL_GetNumJoystickAxes", c.c_int, [c.c_void_p]),
                        ("SDL_GetNumJoystickButtons", c.c_int, [c.c_void_p]),
                        ("SDL_GetNumJoystickHats", c.c_int, [c.c_void_p]),
                        ("SDL_GetJoystickAxis", c.c_int16, [c.c_void_p, c.c_int]),
                        ("SDL_GetJoystickButton", c.c_bool, [c.c_void_p, c.c_int]),
                        ("SDL_GetJoystickHat", c.c_uint8, [c.c_void_p, c.c_int]),
                        ("SDL_GetJoystickAxisInitialState", c.c_bool,
                         [c.c_void_p, c.c_int, c.POINTER(c.c_int16)]),
                        ("SDL_UpdateJoysticks", None, [])):
                    function = getattr(sdl, name)
                    function.restype, function.argtypes = result, arguments
                cls.sdl = sdl
                break
        return cls.sdl or None

    def __init__(self):
        self.pad = None
        self.shake, self.has_motion = ShakeDetector(1.2), False
        sdl = self.library()
        self.ready = False
        if sdl:
            # No SDL window here: without this a controller is read only while one has focus.
            sdl.SDL_SetHint(b"SDL_JOYSTICK_ALLOW_BACKGROUND_EVENTS", b"1")
            self.ready = bool(sdl.SDL_InitSubSystem(SDL_INIT_GAMEPAD))

    def state(self):
        """(name, {pressed buttons}, (lx, ly, rx, ry) in -1..1, (l2, r2) in 0..1), or None without a controller."""
        if not self.ready:
            return None
        sdl = self.sdl
        sdl.SDL_UpdateGamepads()            # also finds controllers connected since
        sdl.SDL_FlushEvents(0, 0xFFFF)      # nobody reads the event queue here
        if self.pad and not sdl.SDL_GamepadConnected(self.pad):
            sdl.SDL_CloseGamepad(self.pad)
            self.pad = None
        if not self.pad:
            count = ctypes.c_int(0)
            ids = sdl.SDL_GetGamepads(ctypes.byref(count))
            if ids:
                if count.value > 0:
                    self.pad = sdl.SDL_OpenGamepad(ids[0])
                sdl.SDL_free(ids)
            if not self.pad:
                return None
        pad = self.pad
        pressed = {name for i, name in enumerate(SDL_BUTTONS) if sdl.SDL_GetGamepadButton(pad, i)}
        if sdl.SDL_GetGamepadButton(pad, SDL_TOUCHPAD):
            pressed.add("touchpad")
        if sdl.SDL_GetGamepadButton(pad, SDL_MISC1):
            pressed.add("shake")
        # Shaken for real: the game counts it as the shake too (runtime_pad.c, threshold 1.2 g).
        motion = accelerometer(sdl, pad)
        self.has_motion = motion is not None
        if motion is not None and self.shake.update(motion):
            pressed.add("shake")
        axes = tuple(max(-1.0, sdl.SDL_GetGamepadAxis(pad, i) / 32767) for i in range(4))
        triggers = tuple(max(0.0, sdl.SDL_GetGamepadAxis(pad, i) / 32767) for i in (4, 5))
        name = (sdl.SDL_GetGamepadName(pad) or b"").decode("utf-8", "replace")
        return name, pressed, axes, triggers

    def rumble(self, seconds):
        if self.ready and self.pad:
            self.sdl.SDL_RumbleGamepad(self.pad, 0xC000, 0xC000, int(seconds * 1000))

    def close(self):
        if self.ready:
            if self.pad:
                self.sdl.SDL_RumbleGamepad(self.pad, 0, 0, 0)
                self.sdl.SDL_CloseGamepad(self.pad)
            self.sdl.SDL_QuitSubSystem(SDL_INIT_GAMEPAD)
        self.pad, self.ready = None, False


# DirectInput controllers (gow3_pc/src/runtime_pad.c current_joystick): read as raw joysticks, their
# buttons and axes by number. tlou.ini: dinput (1: controllers SDL has no mapping for, force: every
# controller, 0: off), dinput_buttons (the PS4 button of each joystick button in order, "-" for
# none) and dinput_axes ("<left x>,<left y>,<right x>,<right y>", -1 for none).
# The buttons, then the d-pad: a pad whose d-pad is buttons maps them; its hat is always the d-pad.
DINPUT_ACTIONS = [action for group, rows in CONTROLS if group == "Botões" for action, _, _ in rows]
DINPUT_DPAD = [action for group, rows in CONTROLS if group == "Direcional" for action, _, _ in rows]
DINPUT_ACTIONS += DINPUT_DPAD
DINPUT_DEFAULT_BUTTONS = ("square,cross,circle,triangle,l1,r1,l2,r2,touchpad_right,options,l3,r3,-,"
                          "touchpad_left")
# dinput_axes in order: the sticks, L2 and R2 (-1: the triggers are buttons), then the shake axis
# (moved back and forth fast it shakes the controller; -1: none).
DINPUT_STICKS = ("Stick esquerdo, horizontal", "Stick esquerdo, vertical", "Stick direito, horizontal",
                 "Stick direito, vertical")
DINPUT_DEFAULT_AXES = [0, 1, 2, 3, -1, -1, -1]
DINPUT_AXIS_ACTIONS = {"l2": 4, "r2": 5, "shake": 6}   # buttons that may be an axis instead


def dinput_buttons(text):
    """{action: joystick button} of a dinput_buttons value (the default without one)."""
    names = [n.strip().lower() for n in (text or DINPUT_DEFAULT_BUTTONS).split(",")]
    found = {}
    for index, name in enumerate(names):
        name = "touchpad_left" if name == "touchpad" else name
        if name in DINPUT_ACTIONS and name not in found:
            found[name] = index
    return found


def dinput_buttons_text(buttons):
    """The dinput_buttons value of {action: joystick button}."""
    names = ["-"] * (max(buttons.values(), default=-1) + 1)
    for action, index in buttons.items():
        names[index] = action
    return ",".join(names) or "-"


def dinput_axes(text):
    """The seven axes of a dinput_axes value (four sticks, two triggers, the shake axis)."""
    try:
        axes = [int(v) for v in text.split(",")] if text else []
    except ValueError:
        axes = []
    if len(axes) in (4, 6):
        axes += [-1] * (7 - len(axes))
    return axes if len(axes) == 7 else list(DINPUT_DEFAULT_AXES)


class ShakeDetector:
    """runtime_pad.c shake_detect: how far a value (a number, or the accelerometer's vector in g)
    moved, decaying over 150 ms, and how many strong moves in a row (over 300 ms); past
    `threshold` with 2.5 of them the shake holds 0.4 s more."""

    def __init__(self, threshold):
        self.threshold, self.last, self.activity, self.swings, self.time, self.until = \
            threshold, None, 0.0, 0.0, 0.0, 0.0

    def update(self, value):
        now = time.monotonic()
        value = tuple(value) if isinstance(value, (tuple, list)) else (value,)
        if self.last is not None:
            dt = now - self.time
            moved = math.sqrt(sum((a - b) ** 2 for a, b in zip(value, self.last)))
            self.activity = self.activity * math.exp(-dt / 0.15) + moved
            self.swings = self.swings * math.exp(-dt / 0.3) + (1.0 if moved > 0.2 * self.threshold else 0.0)
        self.last, self.time = value, now
        if self.activity > self.threshold and self.swings >= 2.5:
            self.until = now + 0.4
        return now < self.until


SDL_SENSOR_ACCEL, SDL_STANDARD_GRAVITY = 1, 9.80665


def accelerometer(sdl, pad):
    """The gamepad's accelerometer in g after turning it on, or None without one."""
    if not sdl.SDL_GamepadHasSensor(pad, SDL_SENSOR_ACCEL):
        return None
    if not sdl.SDL_GamepadSensorEnabled(pad, SDL_SENSOR_ACCEL):
        sdl.SDL_SetGamepadSensorEnabled(pad, SDL_SENSOR_ACCEL, True)
    data = (ctypes.c_float * 3)()
    if not sdl.SDL_GetGamepadSensorData(pad, SDL_SENSOR_ACCEL, data, 3):
        return None
    return tuple(v / SDL_STANDARD_GRAVITY for v in data)


class JoystickReader:
    """A controller read as a raw joystick. pick: "unmapped" the first one SDL has no gamepad mapping
    for (the game's dinput=1), "any" the first one (dinput=force), "prefer_unmapped" the first
    unmapped one, else the first one (the remap window). ready is False without SDL3.dll."""

    def __init__(self, pick="prefer_unmapped"):
        self.stick, self.pick = None, pick
        # A controller SDL recognizes also opens as a gamepad: its accelerometer in g (None without).
        self.gamepad, self.motion = None, None
        sdl = PadReader.library()
        self.ready = False
        if sdl:
            sdl.SDL_SetHint(b"SDL_JOYSTICK_ALLOW_BACKGROUND_EVENTS", b"1")
            self.ready = bool(sdl.SDL_InitSubSystem(SDL_INIT_GAMEPAD))

    def state(self):
        """(name, mapped by SDL, [axes in -1..1], {pressed buttons}, hat), or None without a controller."""
        if not self.ready:
            return None
        sdl = PadReader.sdl
        sdl.SDL_UpdateJoysticks()
        sdl.SDL_FlushEvents(0, 0xFFFF)
        if self.stick and not sdl.SDL_JoystickConnected(self.stick):
            sdl.SDL_CloseJoystick(self.stick)
            self.stick = None
            if self.gamepad:
                sdl.SDL_CloseGamepad(self.gamepad)
                self.gamepad = None
        self.motion = None
        if not self.stick:
            count = ctypes.c_int(0)
            ids = sdl.SDL_GetJoysticks(ctypes.byref(count))
            if ids:
                found = [ids[i] for i in range(count.value)]
                sdl.SDL_free(ids)
                unmapped = [i for i in found if not sdl.SDL_IsGamepad(i)]
                choice = {"unmapped": unmapped, "any": found}.get(self.pick, unmapped or found)
                if choice:
                    self.stick = sdl.SDL_OpenJoystick(choice[0])
            if not self.stick:
                return None
        stick = self.stick
        axes = [max(-1.0, sdl.SDL_GetJoystickAxis(stick, i) / 32767) for i in range(sdl.SDL_GetNumJoystickAxes(stick))]
        pressed = {i for i in range(sdl.SDL_GetNumJoystickButtons(stick)) if sdl.SDL_GetJoystickButton(stick, i)}
        hat = sdl.SDL_GetJoystickHat(stick, 0) if sdl.SDL_GetNumJoystickHats(stick) > 0 else 0
        name = (sdl.SDL_GetJoystickName(stick) or b"").decode("utf-8", "replace")
        mapped = bool(sdl.SDL_IsGamepad(sdl.SDL_GetJoystickID(stick)))
        if mapped and not self.gamepad:
            self.gamepad = sdl.SDL_OpenGamepad(sdl.SDL_GetJoystickID(stick))
        if self.gamepad:
            self.motion = accelerometer(sdl, self.gamepad)
        return name, mapped, axes, pressed, hat

    def close(self):
        if self.ready:
            if self.gamepad:
                PadReader.sdl.SDL_CloseGamepad(self.gamepad)
            if self.stick:
                PadReader.sdl.SDL_CloseJoystick(self.stick)
            PadReader.sdl.SDL_QuitSubSystem(SDL_INIT_GAMEPAD)
        self.stick, self.gamepad, self.ready = None, None, False


class GameReader:
    """The controller as the game reads it (gow3_pc/src/runtime_pad.c), for the Controller tab's
    drawing; the same state() as PadReader. dinput "1": an SDL gamepad, else a controller SDL has no
    mapping for through the DirectInput map; "force": the first controller through the map; "0": SDL
    gamepads only. The map (dinput_buttons, dinput_axes) is read again every half second: the remap
    window changes it."""

    def __init__(self, mode):
        self.mode = mode
        self.pad = PadReader() if mode != "force" else None
        self.stick = JoystickReader("any" if mode == "force" else "unmapped") if mode != "0" else None
        self.ready = bool((self.pad and self.pad.ready) or (self.stick and self.stick.ready))
        self.loaded = 0.0
        self.buttons, self.axes = {}, list(DINPUT_DEFAULT_AXES)
        self.shake = ShakeDetector(2.5)

    def mapped(self):
        """The DirectInput controller's state through the map, or None without one."""
        read = self.stick.state() if self.stick and self.stick.ready else None
        if read is None:
            return None
        if time.monotonic() - self.loaded > 0.5:
            ini = read_ini()
            self.buttons = dinput_buttons(ini.get("dinput_buttons", ""))
            self.axes = dinput_axes(ini.get("dinput_axes", ""))
            self.loaded = time.monotonic()
        name, _, values, held, hat = read
        pressed = {action for action, index in self.buttons.items() if index in held}
        pressed |= {name for bit, name in ((1, "up"), (2, "right"), (4, "down"), (8, "left")) if hat & bit}

        def value(index):
            return values[index] if 0 <= index < len(values) else 0.0

        def trigger(index):
            if not 0 <= index < len(values):
                return 0.0
            rest = ctypes.c_int16(0)
            if PadReader.sdl.SDL_GetJoystickAxisInitialState(self.stick.stick, index, ctypes.byref(rest)) \
                    and rest.value < -16000:
                return (values[index] + 1) / 2   # rests at -1
            return max(0.0, values[index])

        sticks = tuple(value(i) for i in self.axes[:4])
        triggers = tuple(1.0 if button in pressed else trigger(i) for button, i in zip(("l2", "r2"), self.axes[4:6]))
        if 0 <= self.axes[6] < len(values) and self.shake.update(values[self.axes[6]]):
            pressed.add("shake")
        return name, pressed, sticks, triggers

    def state(self):
        self.through_map = False
        if self.pad:
            read = self.pad.state()
            if read:
                return read
        read = self.mapped()
        self.through_map = read is not None
        return read

    def rumble(self, seconds):
        if self.pad:   # a controller read through the map has no vibration in the game
            self.pad.rumble(seconds)

    def close(self):
        for reader in (self.pad, self.stick):
            if reader:
                reader.close()
        self.pad = self.stick = None
        self.ready = False


def rounded(canvas, x0, y0, x1, y1, r, **options):
    """A rounded rectangle (a smoothed polygon)."""
    points = [x0 + r, y0, x1 - r, y0, x1, y0, x1, y0 + r, x1, y1 - r, x1, y1, x1 - r, y1, x0 + r, y1, x0, y1,
              x0, y1 - r, x0, y0 + r, x0, y0]
    return canvas.create_polygon(points, smooth=True, **options)


class PadView:
    """The Controller tab's drawing: a controller whose buttons light up, sticks move and triggers
    fill. show() takes the combined state of the controller and the bound keys."""
    W, H = 720, 360
    FACE = {"triangle": "#4fd1a5", "circle": "#ff6b6b", "cross": "#7fa8ff", "square": "#e88bd7"}
    LIT_DIM = "#4a3517"   # the accent, dimmed: lit areas that carry text or other marks
    STICK_TRAVEL = 16

    def __init__(self, parent):
        c = self.canvas = tk.Canvas(parent, width=self.W, height=self.H, bg=PANEL, highlightthickness=0,
                                    takefocus=1)
        self.lights = {}    # name: [(item, idle options, lit options)]
        self.lit = {}
        self.offset = [0, 0]
        self.shake_until = 0.0
        self.sticks, self.triggers = {}, {}
        self.build()

    def light(self, name, item, idle, lit):
        self.canvas.itemconfigure(item, **idle)
        self.lights.setdefault(name, []).append((item, idle, lit))

    def build(self):
        c, W = self.canvas, self.W
        left = [(360, 92), (250, 88), (178, 82), (140, 98), (116, 150), (100, 240), (98, 300), (116, 340),
                (156, 346), (186, 326), (222, 282), (268, 266), (360, 264)]
        outline = left + [(W - x, y) for x, y in reversed(left[1:-1])]
        flat = [v for point in outline for v in point]
        c.create_polygon([v + (6 if i % 2 == 0 else 8) for i, v in enumerate(flat)], smooth=True, splinesteps=24,
                         fill="#050505")
        c.create_polygon(flat, smooth=True, splinesteps=24, fill="#1c1c1c", outline="#303030", width=2)
        small = ("Segoe UI Semibold", 8)
        tiny = ("Segoe UI", 7)

        # Triggers (a gauge that fills) and shoulder buttons.
        for side, x0 in (("l", 150), ("r", W - 250)):
            rounded(c, x0, 18, x0 + 100, 46, 10, fill="#121212", outline="#303030", width=2)
            bar = c.create_rectangle(x0 + 4, 22, x0 + 4, 42, fill=ACCENT, width=0)
            self.triggers[side + "2"] = (bar, x0 + 4, x0 + 96)
            label = c.create_text(x0 + 50, 32, text=side.upper() + "2", font=small)
            self.light(side + "2", label, {"fill": MUTED}, {"fill": BG})
            bumper = rounded(c, x0, 56, x0 + 100, 78, 10, width=2)
            self.light(side + "1", bumper, {"fill": "#252525", "outline": "#333333"}, {"fill": ACCENT, "outline": ACCENT_HOT})
            label = c.create_text(x0 + 50, 67, text=side.upper() + "1", font=small)
            self.light(side + "1", label, {"fill": MUTED}, {"fill": BG})

        # D-pad: four arms pointing at its centre.
        cx, cy = 196, 160
        arms = {"up": [(-12, -36), (12, -36), (12, -14), (0, -4), (-12, -14)],
                "down": [(-12, 36), (12, 36), (12, 14), (0, 4), (-12, 14)],
                "left": [(-36, -12), (-36, 12), (-14, 12), (-4, 0), (-14, -12)],
                "right": [(36, -12), (36, 12), (14, 12), (4, 0), (14, -12)]}
        c.create_oval(cx - 46, cy - 46, cx + 46, cy + 46, fill="#181818", outline="")
        for name, points in arms.items():
            arm = c.create_polygon([v for x, y in points for v in (cx + x, cy + y)], width=2)
            self.light(name, arm, {"fill": "#2a2a2a", "outline": "#363636"}, {"fill": ACCENT, "outline": ACCENT_HOT})

        # Face buttons with their symbols.
        cx, cy, d, r = W - 196, 160, 34, 16
        c.create_oval(cx - 56, cy - 56, cx + 56, cy + 56, fill="#181818", outline="")
        for name, (dx, dy) in (("triangle", (0, -d)), ("circle", (d, 0)), ("cross", (0, d)), ("square", (-d, 0))):
            x, y, color = cx + dx, cy + dy, self.FACE[name]
            base = c.create_oval(x - r, y - r, x + r, y + r, width=2)
            self.light(name, base, {"fill": "#252525", "outline": "#363636"}, {"fill": color, "outline": color})
            if name == "triangle":
                marks = [c.create_polygon(x, y - 8, x + 8, y + 6, x - 8, y + 6, fill="", width=2)]
                key = "outline"
            elif name == "circle":
                marks = [c.create_oval(x - 7, y - 7, x + 7, y + 7, width=2)]
                key = "outline"
            elif name == "square":
                marks = [c.create_rectangle(x - 7, y - 7, x + 7, y + 7, width=2)]
                key = "outline"
            else:
                marks = [c.create_line(x - 7, y - 7, x + 7, y + 7, width=2, capstyle="round"),
                         c.create_line(x + 7, y - 7, x - 7, y + 7, width=2, capstyle="round")]
                key = "fill"
            for mark in marks:
                self.light(name, mark, {key: color}, {key: BG})

        # Touchpad (two halves, as the game sees its clicks), light bar, Share, Options, PS.
        rounded(c, 290, 96, 430, 176, 14, fill="#202020", outline="#333333", width=2)
        self.light_bar = rounded(c, 314, 89, 406, 93, 2, fill="#2a2a2a", outline="")
        for name, x0, x1 in (("touchpad_left", 296, 359), ("touchpad_right", 361, 424)):
            half = c.create_rectangle(x0, 102, x1, 170, width=0)
            self.light(name, half, {"fill": ""}, {"fill": self.LIT_DIM})
        c.create_line(360, 104, 360, 168, fill="#2c2c2c", dash=(2, 3))
        c.create_text(360, 136, text="TOUCHPAD", font=tiny, fill="#4a4a4a")
        for name, x, text in (("share", 266, "SHARE"), ("options", W - 266, "OPTIONS")):
            pill = rounded(c, x - 5, 98, x + 5, 120, 5, width=1)
            self.light(name, pill, {"fill": "#2a2a2a", "outline": "#3a3a3a"}, {"fill": ACCENT, "outline": ACCENT_HOT})
            c.create_text(x, 130, text=text, font=tiny, fill="#5a5a5a")
        ps = c.create_oval(349, 225, 371, 247, width=2)
        self.light("ps", ps, {"fill": "#222222", "outline": "#363636"}, {"fill": ACCENT, "outline": ACCENT_HOT})
        label = c.create_text(360, 236, text="PS", font=tiny)
        self.light("ps", label, {"fill": "#6a6a6a"}, {"fill": BG})

        # Sticks: a well, a ring for the walk key's reach, the cap and its dot.
        for side, x in (("l", 282), ("r", W - 282)):
            y = 228
            c.create_oval(x - 32, y - 32, x + 32, y + 32, fill="#111111", outline="#2e2e2e", width=2)
            ring = c.create_oval(x, y, x, y, outline=ACCENT, dash=(3, 3), state="hidden")
            cap = c.create_oval(x - 20, y - 20, x + 20, y + 20, width=2)
            self.light(side + "3", cap, {"fill": "#2b2b2b", "outline": "#3c3c3c"},
                       {"fill": self.LIT_DIM, "outline": ACCENT_HOT})
            dot = c.create_oval(x - 3, y - 3, x + 3, y + 3, fill=MUTED, outline="")
            self.sticks[side] = (x, y, ring, cap, dot)

    def set_lit(self, name, on):
        if self.lit.get(name) == on:
            return
        self.lit[name] = on
        for item, idle, lit in self.lights.get(name, ()):
            self.canvas.itemconfigure(item, **(lit if on else idle))

    def shake(self, seconds):
        self.shake_until = max(self.shake_until, time.monotonic() + seconds)

    def show(self, pressed, sticks, triggers, walk=None, connected=False):
        """pressed: lit names; sticks: {"l"/"r": (x, y)} in -1..1; triggers: {"l2"/"r2": 0..1};
        walk: the left stick's reach while the walk key holds it back (0..1), or None."""
        c = self.canvas
        shaking = time.monotonic() < self.shake_until
        offset = [random.randint(-3, 3), random.randint(-2, 2)] if shaking else [0, 0]
        if offset != self.offset:
            c.move("all", offset[0] - self.offset[0], offset[1] - self.offset[1])
            self.offset = offset
        ox, oy = offset
        for name in self.lights:
            if name not in self.triggers:
                self.set_lit(name, name in pressed)
        for name, (bar, x0, x1) in self.triggers.items():
            value = triggers.get(name, 0.0)
            c.coords(bar, x0 + ox, 22 + oy, x0 + ox + (x1 - x0) * value, 42 + oy)
            c.itemconfigure(bar, state="normal" if value > 0.01 else "hidden")
            self.set_lit(name, value > 0.5)
        for side, (x, y, ring, cap, dot) in self.sticks.items():
            sx, sy = sticks.get(side, (0.0, 0.0))
            px, py = x + ox + sx * self.STICK_TRAVEL, y + oy + sy * self.STICK_TRAVEL
            c.coords(cap, px - 20, py - 20, px + 20, py + 20)
            c.coords(dot, px - 3, py - 3, px + 3, py + 3)
            c.itemconfigure(dot, fill=ACCENT if sx * sx + sy * sy > 0.04 else MUTED)
            if side == "l" and walk is not None:
                reach = self.STICK_TRAVEL * walk + 20
                c.coords(ring, x + ox - reach, y + oy - reach, x + ox + reach, y + oy + reach)
                c.itemconfigure(ring, state="normal")
            else:
                c.itemconfigure(ring, state="hidden")
        c.itemconfigure(self.light_bar, fill="#4b7bec" if connected else "#2a2a2a")


class Launcher(tk.Tk):
    WIDTH, HEIGHT = 1180, 818   # room for Video memory (14 Nov), the light beams (24 Nov), anisotropic filtering (25 Nov), the extra shadows and the texture quality and detail distance (29 Nov 2026)

    def __init__(self, seconds=0):
        # Its own taskbar entry and icon, not those of pythonw.exe (a Windows thing: on Linux the
        # window has no taskbar group of its own).
        if sys.platform == "win32":
            ctypes.windll.shell32.SetCurrentProcessExplicitAppUserModelID("TLOU.Remastered.Launcher")
        super().__init__()
        self.seconds = seconds
        self.process = None
        self.overrides = read_overrides()
        self.disabled = set()   # live toggles switched off in the debug menu
        self.was_running = False
        self.debug_window = None
        self.folders_window = None
        self.post_window = None
        self.light_window = None
        self.controls_window = None
        self.language = read_ui_language()
        self.folders = read_folders()
        self.title("The Last of Us Remastered")
        self.configure(bg=BG)
        self.resizable(False, False)
        self.geometry(f"{self.WIDTH}x{self.HEIGHT}")
        self.art = load_art(self.WIDTH, self.HEIGHT, game_folder(self.folders))
        self.game_icon = None
        self.set_icon()
        self.style()
        self.ready_message = None
        # Updates: a newer release (looked for at every start) shows the update button beside PLAY.
        self.update_release = None
        self.update_busy = False
        self.update_note = None   # (text key, values) of the status line: an update found or on its way
        self.build()
        self.refresh()
        self.after(3000, lambda: threading.Thread(target=updater.cleanup, args=(ROOT,), daemon=True).start())
        self.after(1000, self.check_updates)

    def set_icon(self):
        """The window's icon, also for the windows opened from this one."""
        if ICON.is_file():
            if sys.platform == "win32":
                self.iconbitmap(default=str(ICON))
                return
            # Tk on X11/Wayland has no iconbitmap (a Windows-only option): Pillow reads the
            # .ico and Tk takes a PNG from memory.
            try:
                import io
                from PIL import Image
                buffer = io.BytesIO()
                Image.open(ICON).convert("RGBA").save(buffer, format="PNG")
                self.game_icon = tk.PhotoImage(data=buffer.getvalue())
                self.iconphoto(True, self.game_icon)
                return
            except (ImportError, OSError, ValueError, tk.TclError):
                pass
        game = game_folder(self.folders)
        picture = game / GAME_ICON
        if picture.is_file():
            try:
                self.game_icon = tk.PhotoImage(file=str(picture))
                self.iconphoto(True, self.game_icon)
            except tk.TclError:
                pass
            threading.Thread(target=game_shortcut, args=(game,), daemon=True).start()

    def t(self, key):
        return TEXTS[self.language][key]

    def labels(self, options):
        """{text on screen: value} of a table keyed by text keys (other keys are shown as they are)."""
        return {self.t(k) if k in KEYS else k: v for k, v in options.items()}

    def build(self):
        """The whole window: called again when the launcher's language changes."""
        for child in self.winfo_children():
            if child not in (self.debug_window, self.folders_window, self.controls_window, self.post_window,
                             self.light_window):
                child.destroy()
        ini, switches = read_ini(), read_switches()
        canvas = self.canvas = tk.Canvas(self, width=self.WIDTH, height=self.HEIGHT, bg=BG, highlightthickness=0)
        canvas.place(x=0, y=0)
        if self.art:
            canvas.create_image(self.WIDTH, 0, image=self.art, anchor="ne")
        x = 44
        canvas.create_text(x, 30, text="THE LAST OF US", anchor="nw", fill=TEXT, font=("Segoe UI Light", 32))
        subtitle = canvas.create_text(x + 2, 84, text=f"REMASTERED   ·   {self.t('subtitle')}", anchor="nw",
                                      fill=ACCENT, font=("Segoe UI Semibold", 10))
        release = gow3_data.release_text(ROOT)
        if release:   # the port release in use, beside the subtitle
            canvas.create_text(canvas.bbox(subtitle)[2] + 14, 85, text=f"v{release}", anchor="nw", fill=MUTED,
                               font=("Segoe UI", 9))

        panel = tk.Frame(self, bg=BG)
        panel.place(x=x, y=124, width=460)
        panel.columnconfigure(1, weight=1)
        row = self.section(panel, 0, self.t("language"))
        self.ui_labels = {name: code for code, name in UI_LANGUAGES.items()}
        self.ui_language = self.choice(panel, row, self.t("ui_language"), list(self.ui_labels),
                                       UI_LANGUAGES[self.language], self.change_language)
        self.system_labels = {name: code for code, name in SYSTEM_LANGUAGES.items()}
        system = ini.get("system_language", "1")
        self.system_language = self.choice(panel, row + 1, self.t("system_language"), list(self.system_labels),
                                           SYSTEM_LANGUAGES.get(system, SYSTEM_LANGUAGES["1"]))
        self.info(panel, row + 1, "system_language")
        row = self.section(panel, row + 2, self.t("video"))
        self.display_labels = self.labels(DISPLAY)
        self.display = self.choice(panel, row, self.t("display"), list(self.display_labels),
                                   key_for(self.display_labels, ini.get("display_mode"), self.t("borderless")))
        res = ini.get("output_res", "1920x1080")
        self.resolution_labels = {resolution_label(size): size
                                  for size in RESOLUTIONS + ([res] if res not in RESOLUTIONS else [])}
        self.resolution = self.choice(panel, row + 1, self.t("resolution"), list(self.resolution_labels),
                                      resolution_label(res))
        fps = ini.get("fps_limit", "60")
        self.fps = self.choice(panel, row + 2, self.t("fps"), FPS if fps in FPS else FPS + [fps], fps)
        # XeSS only with Intel's libxess.dll beside the runtime (in the release package; in a
        # build from source: tools/fetch_aa_files.sh xess), or when it is already the saved choice.
        upscalers = dict(UPSCALERS)
        if not (ROOT / "gow3_pc/out/libxess.dll").is_file() and ini.get("upscaler") != "xess":
            upscalers.pop("XeSS")
        self.upscaler_labels = self.labels(upscalers)
        self.upscaler = self.choice(panel, row + 3, self.t("upscaler"), list(self.upscaler_labels),
                                    key_for(self.upscaler_labels, ini.get("upscaler"), self.t("off")))
        self.preset_labels = self.labels(PRESETS)
        self.preset = self.choice(panel, row + 4, self.t("quality"), list(self.preset_labels),
                                  key_for(self.preset_labels, ini.get("preset"), self.t("q_native")))
        self.vsync_labels = {self.t(key): key for key in VSYNC_MODES}
        on = ini.get("vsync", "0") == "1"
        mode = ini.get("vsync_on_mode", "fifo") if on else ini.get("vsync_off_mode", "mailbox")
        current = next((key for key, (state, _, value) in VSYNC_MODES.items() if state == on and value == mode),
                       "vs_fifo" if on else "vs_mailbox")
        self.vsync = self.choice(panel, row + 5, self.t("vsync"), list(self.vsync_labels), self.t(current))
        self.show_fps = self.check(panel, row + 6, self.t("show_fps"), ini.get("show_fps", "1") == "1")
        self.ambient_half = self.check(panel, row + 7, self.t("ambient_half"), switches["ambient_half"])
        self.quarter_depth = self.check(panel, row + 8, self.t("quarter_depth"), switches["quarter_depth"])
        self.vram_labels = {self.t(key): value for key, value in LOW_VRAM.items()}
        self.low_vram = self.choice(panel, row + 9, self.t("vram"), list(self.vram_labels),
                                    key_for(self.vram_labels, switches["low_vram"], self.t("vram_auto")),
                                    self.change_vram)
        self.info(panel, row + 9, "vram")
        self.aniso_labels = {self.t("aniso_off"): "0", **{level + "x": level for level in ANISO_LEVELS}}
        self.aniso = self.choice(panel, row + 10, self.t("aniso"), list(self.aniso_labels),
                                 key_for(self.aniso_labels, ini.get("anisotropic_filter"), self.t("aniso_off")))
        self.info(panel, row + 10, "aniso")
        self.texture_labels = {self.t("texture_high"): "high", self.t("texture_low"): "low"}
        self.texture_quality = self.choice(panel, row + 11, self.t("texture_quality"), list(self.texture_labels),
                                           key_for(self.texture_labels, ini.get("texture_quality"),
                                                   self.t("texture_high")))
        self.info(panel, row + 11, "texture_quality")
        self.detail_labels = {self.t("detail_default"): "100", **{d + "%": d for d in DETAIL_DISTANCES}}
        self.detail_distance = self.choice(panel, row + 12, self.t("detail_distance"), list(self.detail_labels),
                                           key_for(self.detail_labels, ini.get("fade_distance"),
                                                   self.t("detail_default")))
        self.info(panel, row + 12, "detail_distance")
        self.info(panel, row + 3, "upscaler")
        self.info(panel, row + 4, "quality")
        self.info(panel, row + 5, "vsync")
        self.info(panel, row + 7, "ambient_half")
        self.info(panel, row + 8, "quarter_depth")
        row = self.section(panel, row + 13, self.t("game"))
        self.post_off = post_effects_off(ini, switches)
        if "post_effects_off" not in ini:    # once, from the old motion blur switch
            write_ini({"post_effects_off": ",".join(n for n in POST_EFFECTS if n in self.post_off) or "none"})
        tk.Button(panel, text=self.t("post_effects"), command=self.open_post_effects, bg=PANEL, fg=TEXT, bd=0,
                  cursor="hand2", activebackground="#222", activeforeground=ACCENT, font=("Segoe UI", 10),
                  anchor="w", padx=8).grid(row=row, column=0, columnspan=2, sticky="w", pady=2)
        self.job_sleep = self.check(panel, row + 1, self.t("job_sleep"), switches["job_sleep"])
        self.profile = self.check(panel, row + 2, self.t("profile"), switches["profile"])
        self.background_shaders = self.check(panel, row + 3, self.t("background_shaders"), switches["background_shaders"])
        self.shader_prep = self.check(panel, row + 4, self.t("shader_prep"), switches.get("shader_prep", False))
        self.pro_shadows = tk.BooleanVar(value=switches["pro_shadows"])
        self.volumetric_rays = tk.BooleanVar(value=switches.get("volumetric_rays", False))
        self.extra_shadows = tk.BooleanVar(value=ini.get("fire_shadows", "0") == "1")
        tk.Button(panel, text=self.t("light_options"), command=self.open_light_options, bg=PANEL, fg=TEXT, bd=0,
                  cursor="hand2", activebackground="#222", activeforeground=ACCENT, font=("Segoe UI", 10),
                  anchor="w", padx=8).grid(row=row + 5, column=0, columnspan=2, sticky="w", pady=2)
        self.info(panel, row, "post_effects")
        self.info(panel, row + 1, "job_sleep")
        self.info(panel, row + 2, "profile")
        self.info(panel, row + 3, "background_shaders")
        self.info(panel, row + 4, "shader_prep")
        self.info(panel, row + 5, "light_options")

        self.play_button = tk.Button(self, text=self.t("play"), command=self.play, bg=ACCENT, fg=BG,
                                     activebackground=ACCENT_HOT, activeforeground=BG, bd=0, relief="flat",
                                     font=("Segoe UI Semibold", 15), cursor="hand2", disabledforeground="#77756f")
        self.play_button.place(x=self.WIDTH - 300, y=self.HEIGHT - 88, width=256, height=52)
        # Placed beside PLAY only once a newer release is found (sync_update_button).
        self.update_button = tk.Button(self, command=self.install_update, bg=PANEL, fg=ACCENT, activebackground="#222",
                                       activeforeground=ACCENT_HOT, bd=0, relief="flat", font=("Segoe UI Semibold", 10),
                                       cursor="hand2", disabledforeground="#77756f", wraplength=170)
        self.sync_update_button()
        # Above the button, wrapped to its width: the line below it holds the links.
        self.status = canvas.create_text(self.WIDTH - 300, self.HEIGHT - 96, anchor="sw", width=256, fill=MUTED,
                                         font=("Segoe UI", 9))
        x = self.WIDTH - 44
        for text, command in ((self.t("debug"), self.open_debug), (self.t("log"), self.open_log),
                              (self.t("folders"), self.open_folders), (self.t("controls"), self.open_controls)):
            x = canvas.bbox(self.link(canvas, x, text, command))[0] - 18
        self.ready_message = self.check_install()

    def style(self):
        style = ttk.Style(self)
        style.theme_use("clam")
        style.configure("TCombobox", fieldbackground=PANEL, background=PANEL, foreground=TEXT, arrowcolor=ACCENT,
                        bordercolor="#2c2c2c", lightcolor=PANEL, darkcolor=PANEL, selectbackground=PANEL,
                        selectforeground=TEXT, padding=3)
        style.map("TCombobox", fieldbackground=[("readonly", PANEL)], foreground=[("readonly", TEXT)],
                  selectbackground=[("readonly", PANEL)], selectforeground=[("readonly", TEXT)],
                  bordercolor=[("focus", ACCENT), ("hover", "#555")])
        style.configure("TNotebook", background=BG, borderwidth=0)
        style.configure("TNotebook.Tab", background=PANEL, foreground=MUTED, padding=(12, 5), borderwidth=0)
        style.map("TNotebook.Tab", background=[("selected", "#222")], foreground=[("selected", TEXT)])
        style.configure("Vertical.TScrollbar", background="#2c2c2c", troughcolor=PANEL, arrowcolor=MUTED, bordercolor=PANEL)
        self.option_add("*TCombobox*Listbox.background", PANEL)
        self.option_add("*TCombobox*Listbox.foreground", TEXT)
        self.option_add("*TCombobox*Listbox.selectBackground", ACCENT)
        self.option_add("*TCombobox*Listbox.selectForeground", BG)

    def section(self, parent, row, title):
        tk.Label(parent, text=title.upper(), bg=BG, fg=ACCENT, font=("Segoe UI Semibold", 9)).grid(
            row=row, column=0, columnspan=2, sticky="w", pady=(10, 3))
        return row + 1

    def choice(self, parent, row, text, values, current, command=None):
        tk.Label(parent, text=text, bg=BG, fg=TEXT, font=("Segoe UI", 10)).grid(row=row, column=0, sticky="w", pady=2)
        variable = tk.StringVar(value=current)
        box = ttk.Combobox(parent, textvariable=variable, values=values, state="readonly", width=24)
        box.grid(row=row, column=1, sticky="e", pady=2)
        box.bind("<<ComboboxSelected>>", lambda _: (box.selection_clear(), (command or self.save)()))
        return variable

    def check(self, parent, row, text, value):
        variable = tk.BooleanVar(value=value)
        tk.Checkbutton(parent, text=text, variable=variable, command=self.save, bg=BG, fg=TEXT, selectcolor=PANEL,
                       activebackground=BG, activeforeground=TEXT, font=("Segoe UI", 10), bd=0,
                       highlightthickness=0, anchor="w").grid(row=row, column=0, columnspan=2, sticky="w")
        return variable

    def info(self, parent, row, key):
        """A small (i) beside a main-screen option; hovering it shows what the option does."""
        texts = INFO_TEXT.get(self.language, INFO_TEXT["en"])
        text = texts.get(key) or INFO_TEXT["en"].get(key)
        if not text:
            return
        icon = tk.Label(parent, text="ⓘ", bg=BG, fg=MUTED, font=("Segoe UI", 10), cursor="question_arrow")
        icon.grid(row=row, column=2, sticky="e", padx=(6, 0))
        tip = {}

        def show(_):
            window = tk.Toplevel(self)
            window.wm_overrideredirect(True)
            window.attributes("-topmost", True)
            tk.Label(window, text=text, bg=PANEL, fg=TEXT, font=("Segoe UI", 9), justify="left",
                     wraplength=320, padx=10, pady=7, bd=1, relief="solid").pack()
            window.update_idletasks()
            x = icon.winfo_rootx() + icon.winfo_width() + 8
            y = icon.winfo_rooty() - 4
            window.wm_geometry(f"+{x}+{y}")
            icon.configure(fg=ACCENT)
            tip["window"] = window

        def hide(_):
            if tip.get("window"):
                tip.pop("window").destroy()
            icon.configure(fg=MUTED)

        icon.bind("<Enter>", show)
        icon.bind("<Leave>", hide)

    def link(self, canvas, x, text, command):
        item = canvas.create_text(x, self.HEIGHT - 26, text=text, anchor="e", fill=ACCENT, font=("Segoe UI", 9, "underline"))
        canvas.tag_bind(item, "<Button-1>", lambda _: command())
        canvas.tag_bind(item, "<Enter>", lambda _: canvas.configure(cursor="hand2"))
        canvas.tag_bind(item, "<Leave>", lambda _: canvas.configure(cursor=""))
        return item

    def change_language(self):
        self.language = self.ui_labels[self.ui_language.get()]
        self.save()
        window = self.debug_window
        if window is not None and window.winfo_exists():
            window.destroy()
        for window in (self.folders_window, self.controls_window, self.post_window, self.light_window):
            if window is not None and window.winfo_exists():
                window.destroy()
        self.build()

    def check_install(self):
        game = game_folder(self.folders)
        if not (game / "eboot.bin").is_file():
            return self.t("no_game").format(game)
        if not (ROOT / "gow3_pc/out" / ("gow3-probe.exe" if sys.platform == "win32" else "gow3-probe")).is_file():
            return self.t("no_exe")
        return ""

    def switches(self):
        return {"motion_blur": "motion_blur" not in self.post_off, "job_sleep": self.job_sleep.get(), "profile": self.profile.get(),
                "background_shaders": self.background_shaders.get(), "pro_shadows": self.pro_shadows.get(),
                "ambient_half": self.ambient_half.get(), "quarter_depth": self.quarter_depth.get(),
                "low_vram": self.vram_labels.get(self.low_vram.get(), "auto"),
                "volumetric_rays": self.volumetric_rays.get(), "shader_prep": self.shader_prep.get()}

    def change_vram(self):
        """Video memory: 2-3 GB also unticks the PS4 Pro's larger shadow maps."""
        if self.vram_labels.get(self.low_vram.get()) == "on":
            self.pro_shadows.set(False)
        self.save()

    def vsync_ini(self):
        """The VSync list's entry as tlou.ini keys: vsync and that state's mode (the other
        state's mode stays as it is, for the in-game VSync switch)."""
        state, key, value = VSYNC_MODES[self.vsync_labels.get(self.vsync.get(), "vs_mailbox")]
        return {"vsync": state, key: value}

    def save(self):
        write_ini({"display_mode": self.display_labels[self.display.get()],
                   "output_res": self.resolution_labels[self.resolution.get()],
                   "fps_limit": self.fps.get(), "upscaler": self.upscaler_labels[self.upscaler.get()],
                   "preset": self.preset_labels[self.preset.get()], **self.vsync_ini(),
                   "anisotropic_filter": self.aniso_labels[self.aniso.get()],
                   "texture_quality": self.texture_labels[self.texture_quality.get()],
                   "fade_distance": self.detail_labels[self.detail_distance.get()],
                   "show_fps": int(self.show_fps.get()), "fire_shadows": int(self.extra_shadows.get()),
                   "system_language": self.system_labels[self.system_language.get()]})
        SWITCHES.write_text(json.dumps({**self.switches(), "ui_language": self.language, "folders": self.folders,
                                        "overrides": self.overrides},
                                       indent=2) + "\n", encoding="utf-8")

    def refresh(self):
        """Keeps JOGAR and the status line current, also for a game started some other way."""
        def check():
            running = self.process is not None and self.process.poll() is None or game_running()
            self.after(0, lambda: self.show_state(running))
        threading.Thread(target=check, daemon=True).start()
        self.after(2000, self.refresh)

    def show_state(self, running):
        # probe_tlou.py deleted the file at the start: the menu's choices go back once it runs.
        if running and not self.was_running and self.disabled:
            self.after(3000, lambda: write_toggles(toggle_mask(self.disabled)))
        self.was_running = running
        if self.ready_message:
            self.canvas.itemconfigure(self.status, text=self.ready_message, fill=ERROR)
            self.play_button.config(state="disabled", text=self.t("play"), bg=DISABLED)
        elif self.update_busy and self.update_note:
            self.canvas.itemconfigure(self.status, text=self.note(), fill=MUTED)
            self.play_button.config(state="disabled", text=self.t("play"), bg=DISABLED)
        elif running:
            self.canvas.itemconfigure(self.status, text=self.t("running").capitalize(), fill=MUTED)
            self.play_button.config(state="disabled", text=self.t("running"), bg=DISABLED)
        elif self.update_note:
            self.canvas.itemconfigure(self.status, text=self.note(), fill=ACCENT)
            self.play_button.config(state="normal", text=self.t("play"), bg=ACCENT)
        else:
            self.canvas.itemconfigure(self.status, text=self.t("ready"), fill=MUTED)
            self.play_button.config(state="normal", text=self.t("play"), bg=ACCENT)

    def play(self):
        self.save()
        game = game_folder(self.folders)
        if merged_with_base_executable(game):
            messagebox.showerror(self.title(), self.t("merged_old_exe").format(game.name), parent=self)
            return
        self.play_button.config(state="disabled", text=self.t("starting"), bg=DISABLED)
        env = game_env(self.switches(), overrides=self.overrides, folders=self.folders)
        if self.profile.get():
            Path(PROFILE_ENV["GOW3_DUMP_DIR"]).mkdir(parents=True, exist_ok=True)
        RUN_LOG.parent.mkdir(parents=True, exist_ok=True)
        # 0x08000000 is CREATE_NO_WINDOW: a Windows flag, and POSIX refuses a nonzero creationflags.
        kwargs = {"creationflags": 0x08000000} if sys.platform == "win32" else {}
        with RUN_LOG.open("w", encoding="utf-8") as output:
            self.process = subprocess.Popen(
                game_command(python_exe(), self.folders, self.seconds), cwd=ROOT, env=env,
                stdin=subprocess.DEVNULL, stdout=output, stderr=subprocess.STDOUT, **kwargs)

    def note(self):
        key, *values = self.update_note
        return self.t(key).format(*values)

    def check_updates(self):
        """Looks for a newer release in the background; a copy run from the source tree (no VERSION)
        is never updated, nor one RecompLauncher started (it updates the port itself). Offline or
        GitHub's rate limit: nothing is shown."""
        current = updater.installed_version(ROOT)
        if current is None or self.update_busy or updater.managed():
            return
        result = []

        def work():
            try:
                result.append(updater.latest_release(current))
            except Exception:   # offline, rate limit, a bad answer: try again next start
                result.append(None)

        def done():
            if not result:
                self.after(250, done)
                return
            if result[0] and not self.update_busy:
                self.update_release = result[0]
                self.update_note = ("update_available", updater.version_text(result[0]["version"]))
                self.sync_update_button()
                self.show_state(self.process is not None and self.process.poll() is None)
        threading.Thread(target=work, daemon=True).start()
        self.after(250, done)

    def sync_update_button(self):
        """Shows the update button beside PLAY once a newer release was found (also after build())."""
        if not self.update_release:
            self.update_button.place_forget()
            return
        self.update_button.config(text=self.t("update_button").format(updater.version_text(self.update_release["version"])),
                                  state="disabled" if self.update_busy else "normal")
        self.update_button.place(x=self.WIDTH - 300 - 192, y=self.HEIGHT - 88, width=180, height=52)

    def install_update(self):
        release = self.update_release
        if not release or self.update_busy:
            return
        if self.process is not None and self.process.poll() is None or game_running():
            messagebox.showinfo(self.title(), self.t("update_close_game"), parent=self)
            return
        version = updater.version_text(release["version"])
        if not messagebox.askyesno(self.title(), self.t("update_confirm").format(version, round(release["size"] / 1e6))
                                   + f"\n\n{release['page']}", parent=self):
            return
        self.save()   # settings live in analysis/, which the update never touches
        self.update_busy = True
        self.update_note = ("update_downloading", "0%")
        self.sync_update_button()
        self.show_state(False)
        state = {"progress": (0, release["size"]), "error": None, "staged": None}

        def progress(done, total):
            state["progress"] = (done, total)

        def work():
            try:
                archive = updater.download(release, ROOT, progress)
                state["staged"] = updater.stage(archive, ROOT, release["version"])
            except Exception as error:
                state["error"] = str(error) or error.__class__.__name__

        def tick():
            if state["error"]:
                self.update_busy = False
                self.update_note = ("update_available", version)
                self.sync_update_button()
                self.show_state(False)
                messagebox.showerror(self.title(), self.t("update_failed").format(state["error"]), parent=self)
                return
            if state["staged"]:
                self.update_note = ("update_installing",)
                self.show_state(False)
                try:
                    updater.start_apply(ROOT, state["staged"])
                except OSError as error:
                    state["error"] = str(error)
                    tick()
                    return
                self.destroy()   # apply_update.py waits for this process to exit
                return
            done, total = state["progress"]
            self.update_note = ("update_downloading", f"{100 * done / total:.0f}%" if total else f"{done / 1e6:.0f} MB")
            self.show_state(False)
            self.after(200, tick)

        threading.Thread(target=work, daemon=True).start()
        self.after(200, tick)

    def open_debug(self):
        if self.debug_window is not None and self.debug_window.winfo_exists():
            self.debug_window.lift()
            return
        self.debug_window = window = tk.Toplevel(self, bg=BG)
        window.title(self.t("debug"))
        window.geometry(f"640x640+{self.winfo_rootx() + 40}+{self.winfo_rooty() + 20}")
        tk.Label(window, text=self.t("warn"), bg=BG, fg=ERROR, font=("Segoe UI", 10)).pack(anchor="w", padx=14, pady=(12, 8))
        tabs = ttk.Notebook(window)
        tabs.pack(fill="both", expand=True, padx=14)
        self.live_tab(tabs)
        self.startup_tab(tabs)

    def scroll_area(self, tabs, title, note):
        outer = tk.Frame(tabs, bg=PANEL)
        tabs.add(outer, text=title)
        tk.Label(outer, text=note, bg=PANEL, fg=MUTED, font=("Segoe UI", 9), justify="left").pack(anchor="w", padx=10, pady=(8, 4))
        canvas = tk.Canvas(outer, bg=PANEL, highlightthickness=0)
        bar = ttk.Scrollbar(outer, orient="vertical", command=canvas.yview)
        body = tk.Frame(canvas, bg=PANEL)
        body.bind("<Configure>", lambda _: canvas.configure(scrollregion=canvas.bbox("all")))
        canvas.create_window((0, 0), window=body, anchor="nw")
        canvas.configure(yscrollcommand=bar.set)
        canvas.bind("<Enter>", lambda _: canvas.bind_all(
            "<MouseWheel>", lambda e: canvas.winfo_exists() and canvas.yview_scroll(-e.delta // 120, "units")))
        bar.pack(side="right", fill="y")
        canvas.pack(side="left", fill="both", expand=True, padx=(10, 0), pady=(0, 8))
        return outer, body

    def debug_text(self, text):
        """A debug or controls window text in the launcher's language."""
        table = DEBUG_TEXT if text in DEBUG_TEXT else CONTROL_TEXT
        if self.language in DEBUG_LANGUAGES and text in table:
            return table[text][DEBUG_LANGUAGES.index(self.language)]
        return text

    def group(self, body, title):
        tk.Label(body, text=self.debug_text(title), bg=PANEL, fg=ACCENT, font=("Segoe UI Semibold", 10)).pack(anchor="w", pady=(8, 2))

    def option(self, body, text, variable, command):
        tk.Checkbutton(body, text=self.debug_text(text), variable=variable, command=command, bg=PANEL, fg=TEXT, selectcolor=BG,
                       activebackground=PANEL, activeforeground=TEXT, font=("Segoe UI", 10), bd=0,
                       highlightthickness=0, anchor="w").pack(anchor="w")

    def reset_link(self, outer, command):
        button = tk.Button(outer, text=self.t("reset"), command=command, bg=BG, fg=TEXT, bd=0, cursor="hand2",
                           activebackground=BG, activeforeground=ACCENT, font=("Segoe UI", 9))
        button.place(relx=1.0, x=-30, y=6, anchor="ne")

    def live_tab(self, tabs):
        outer, body = self.scroll_area(tabs, self.t("tab_live"), self.t("note_live"))
        variables = {}

        def apply(bit):
            (self.disabled.discard if variables[bit].get() else self.disabled.add)(bit)
            write_toggles(toggle_mask(self.disabled))

        for title, items in TOGGLES:
            self.group(body, title)
            for text, bit in items:
                variables[bit] = tk.BooleanVar(value=bit not in self.disabled)
                self.option(body, text, variables[bit], lambda b=bit: apply(b))

        def reset():
            self.disabled.clear()
            write_toggles(0)
            for variable in variables.values():
                variable.set(True)

        self.reset_link(outer, reset)

    def startup_tab(self, tabs):
        outer, body = self.scroll_area(tabs, self.t("tab_startup"), self.t("note_startup"))
        variables = {}

        def apply(option):
            name, on_value, off_value, default = option[1:]
            wanted = variables[name].get()
            if wanted == default:
                self.overrides.pop(name, None)
            else:
                self.overrides[name] = on_value if wanted else off_value
            self.save()

        for title, items in STARTUP:
            self.group(body, title)
            for option in items:
                text, name, on_value, _, default = option
                current = self.overrides.get(name)
                variables[name] = tk.BooleanVar(value=default if current is None else current == on_value)
                self.option(body, text, variables[name], lambda o=option: apply(o))

        def reset():
            self.overrides.clear()
            self.save()
            for _, items in STARTUP:
                for _, name, _, _, default in items:
                    variables[name].set(default)

        self.reset_link(outer, reset)

    def open_controls(self):
        if self.controls_window is not None and self.controls_window.winfo_exists():
            self.controls_window.lift()
            return
        self.controls_window = window = tk.Toplevel(self, bg=BG)
        window.title(self.t("controls"))
        height = min(940, self.winfo_screenheight() - 80)   # the Controller tab's cards fit at 940
        window.geometry(f"780x{height}+{self.winfo_rootx() + 40}+{max(0, min(self.winfo_rooty() + 20, self.winfo_screenheight() - height - 60))}")
        tabs = ttk.Notebook(window)
        tabs.pack(fill="both", expand=True, padx=14, pady=14)
        # Aim assist (aim_assist in tlou.ini; tools/probe_tlou.py patches the game's aim settings
        # at start): one switch, shown in the Controller and Mouse tabs.
        self.aim_assist = tk.BooleanVar(value=read_ini().get("aim_assist", "1") != "0")
        self.pad_tab(window, tabs)
        self.keys_tab(window, tabs)
        self.mouse_tab(tabs)

    def save_aim_assist(self):
        write_ini({"aim_assist": int(self.aim_assist.get())})

    def pad_tab(self, window, tabs):
        """A drawn controller that follows the controller (SDL3, while the tab is shown) and the bound keys
        and mouse buttons, and the controller's vibration (vibration in tlou.ini, runtime_pad.c)."""
        outer = tk.Frame(tabs, bg=PANEL)
        tabs.add(outer, text=self.debug_text("Controle"))
        tk.Label(outer, text=self.debug_text("Mexa no controle ou aperte as teclas e os botões do mouse configurados: "
                                             "o desenho mostra cada comando."),
                 bg=PANEL, fg=MUTED, font=("Segoe UI", 9), wraplength=560, justify="left").pack(anchor="w", padx=10, pady=(8, 2))
        view = PadView(outer)
        view.canvas.pack(padx=10, pady=(6, 0))
        status = tk.Label(outer, bg=PANEL, fg=MUTED, font=("Segoe UI", 9))
        status.pack(pady=(2, 0))

        card = tk.Frame(outer, bg=BG, highlightthickness=1, highlightbackground="#262626")
        card.pack(fill="x", padx=10, pady=(16, 0))
        tk.Label(card, text=self.debug_text("Vibração").upper(), bg=BG, fg=ACCENT,
                 font=("Segoe UI Semibold", 9)).pack(anchor="w", padx=14, pady=(10, 2))
        row = tk.Frame(card, bg=BG)
        row.pack(anchor="w", fill="x", padx=12, pady=(0, 12))
        vibration = tk.BooleanVar(value=read_ini().get("vibration", "1") != "0")
        state = {"reader": None, "held": set(), "flash": {}, "lookup": {}, "walk_toggle": False, "walk_speed": 0.75,
                 "walking": False, "walk_was": False, "job": None}

        def test():
            view.shake(0.6)
            if state["reader"]:
                state["reader"].rumble(0.6)

        def save():
            write_ini({"vibration": int(vibration.get())})
            tester.config(state="normal" if vibration.get() else "disabled")

        tk.Checkbutton(row, text=self.debug_text("Vibração do controle"), variable=vibration, command=save, bg=BG,
                       fg=TEXT, selectcolor=PANEL, activebackground=BG, activeforeground=TEXT, font=("Segoe UI", 10),
                       bd=0, highlightthickness=0, takefocus=0).pack(side="left")
        tester = tk.Button(row, text=self.debug_text("Testar vibração"), command=test, bg=PANEL, fg=TEXT, bd=0,
                           cursor="hand2", activebackground="#222", activeforeground=ACCENT, font=("Segoe UI", 9),
                           padx=12, pady=3, takefocus=0, disabledforeground="#555")
        tester.pack(side="left", padx=(14, 0))
        tk.Label(row, text=self.debug_text("Vale na próxima vez que o jogo abrir."), bg=BG, fg=MUTED,
                 font=("Segoe UI", 9)).pack(side="left", padx=(14, 0))
        tester.config(state="normal" if vibration.get() else "disabled")

        # Aim assist and the flashlight side by side: the tab fits in the window.
        pair = tk.Frame(outer, bg=PANEL)
        pair.pack(fill="x", padx=10, pady=(10, 0))
        pair.columnconfigure((0, 1), weight=1, uniform="pair")
        aim_card = tk.Frame(pair, bg=BG, highlightthickness=1, highlightbackground="#262626")
        aim_card.grid(row=0, column=0, sticky="nsew", padx=(0, 5))
        tk.Label(aim_card, text=self.debug_text("Mira").upper(), bg=BG, fg=ACCENT,
                 font=("Segoe UI Semibold", 9)).pack(anchor="w", padx=14, pady=(10, 2))
        tk.Checkbutton(aim_card, text=self.debug_text("Assistência de mira"), variable=self.aim_assist,
                       command=self.save_aim_assist, bg=BG, fg=TEXT, selectcolor=PANEL, activebackground=BG,
                       activeforeground=TEXT, font=("Segoe UI", 10), bd=0, highlightthickness=0,
                       takefocus=0).pack(anchor="w", padx=12)
        tk.Label(aim_card, text=self.debug_text("Desligada: o jogo não ajuda a mira a seguir os inimigos. "
                                                "Vale na próxima vez que o jogo abrir."),
                 bg=BG, fg=MUTED, font=("Segoe UI", 9), wraplength=330, justify="left").pack(anchor="w", padx=14,
                                                                                              pady=(0, 10))

        # Flashlight (flashlight_fix in tlou.ini; tools/probe_tlou.py applies the "Flashlight Does Not
        # Turn Off" cheat at start when on, the default).
        flashlight = tk.BooleanVar(value=read_ini().get("flashlight_fix", "1") != "0")

        def save_flashlight():
            write_ini({"flashlight_fix": int(flashlight.get())})

        light_card = tk.Frame(pair, bg=BG, highlightthickness=1, highlightbackground="#262626")
        light_card.grid(row=0, column=1, sticky="nsew", padx=(5, 0))
        tk.Label(light_card, text=self.debug_text("Lanterna").upper(), bg=BG, fg=ACCENT,
                 font=("Segoe UI Semibold", 9)).pack(anchor="w", padx=14, pady=(10, 2))
        tk.Checkbutton(light_card, text=self.debug_text("Lanterna nunca falha"), variable=flashlight,
                       command=save_flashlight, bg=BG, fg=TEXT, selectcolor=PANEL, activebackground=BG,
                       activeforeground=TEXT, font=("Segoe UI", 10), bd=0, highlightthickness=0,
                       takefocus=0).pack(anchor="w", padx=12)
        tk.Label(light_card, text=self.debug_text("Ligada: a lanterna não pisca nem apaga, sem precisar agitar o "
                                                  "controle. Vale na próxima vez que o jogo abrir."),
                 bg=BG, fg=MUTED, font=("Segoe UI", 9), wraplength=330, justify="left").pack(anchor="w", padx=14,
                                                                                              pady=(0, 10))

        # DirectInput controllers (dinput in tlou.ini; the buttons and sticks in open_dinput).
        dinput_card = tk.Frame(outer, bg=BG, highlightthickness=1, highlightbackground="#262626")
        dinput_card.pack(fill="x", padx=10, pady=(10, 0))
        tk.Label(dinput_card, text=self.debug_text("Controle DirectInput").upper(), bg=BG, fg=ACCENT,
                 font=("Segoe UI Semibold", 9)).pack(anchor="w", padx=14, pady=(10, 2))
        dinput_row = tk.Frame(dinput_card, bg=BG)
        dinput_row.pack(anchor="w", fill="x", padx=12)
        mode = read_ini().get("dinput", "1").strip().lower()
        dinput = tk.StringVar(value=mode if mode in ("1", "force", "0") else "1")

        def save_dinput():
            write_ini({"dinput": dinput.get()})
            if state["reader"]:   # the drawing reads the controller as the game will
                state["reader"].close()
                state["reader"] = GameReader(dinput.get())

        for value, text in (("1", "Só controles não reconhecidos"), ("force", "Todos os controles"),
                            ("0", "Desligado")):
            tk.Radiobutton(dinput_row, text=self.debug_text(text), variable=dinput, value=value, command=save_dinput,
                           bg=BG, fg=TEXT, selectcolor=PANEL, activebackground=BG, activeforeground=TEXT,
                           font=("Segoe UI", 10), bd=0, highlightthickness=0, takefocus=0).pack(side="left", padx=(0, 12))
        tk.Button(dinput_row, text=self.debug_text("Remapear…"), command=lambda: self.open_dinput(window), bg=PANEL,
                  fg=TEXT, bd=0, cursor="hand2", activebackground="#222", activeforeground=ACCENT, font=("Segoe UI", 9),
                  padx=12, pady=3, takefocus=0).pack(side="right")
        tk.Label(dinput_card, text=self.debug_text("Para controles que o jogo não reconhece. \"Todos os controles\" usa "
                                                   "este mapeamento também nos reconhecidos (sem vibração). Vale na "
                                                   "próxima vez que o jogo abrir."),
                 bg=BG, fg=MUTED, font=("Segoe UI", 9), wraplength=560, justify="left").pack(anchor="w", padx=14,
                                                                                              pady=(2, 10))

        # Button icons (prompts in tlou.ini, gow3_settings.cpp; the in-game menu has the same choice):
        # auto follows the device used last, the others are fixed.
        icons_card = tk.Frame(outer, bg=BG, highlightthickness=1, highlightbackground="#262626")
        icons_card.pack(fill="x", padx=10, pady=(10, 0))
        tk.Label(icons_card, text=self.debug_text("Ícones dos botões").upper(), bg=BG, fg=ACCENT,
                 font=("Segoe UI Semibold", 9)).pack(anchor="w", padx=14, pady=(10, 2))
        icons_row = tk.Frame(icons_card, bg=BG)
        icons_row.pack(anchor="w", padx=12)
        known_icons = ("auto", "keyboard", "playstation", "xbox", "controller")
        older = {"1": "keyboard", "0": "controller", "gamepad": "controller"}   # GOW3_PROMPTS's older values
        current = read_ini().get("prompts", "auto").strip().lower()
        current = older.get(current, current)
        icons = tk.StringVar(value=current if current in known_icons else "auto")
        for value, text in (("auto", "Automático"), ("keyboard", "Teclado e mouse"), ("playstation", "PlayStation"),
                            ("xbox", "Xbox"), ("controller", "Do controle conectado")):
            tk.Radiobutton(icons_row, text=self.debug_text(text), variable=icons, value=value,
                           command=lambda: write_ini({"prompts": icons.get()}), bg=BG, fg=TEXT, selectcolor=PANEL,
                           activebackground=BG, activeforeground=TEXT, font=("Segoe UI", 10), bd=0,
                           highlightthickness=0, takefocus=0).pack(side="left", padx=(0, 12))
        tk.Label(icons_card, text=self.debug_text(
                     'Automático troca entre teclado e controle conforme o que você usa. "Do controle conectado" segue o '
                     'tipo do controle (letras da Nintendo, por exemplo). Vale na próxima vez que o jogo abrir.'),
                 bg=BG, fg=MUTED, font=("Segoe UI", 9), wraplength=560, justify="left").pack(anchor="w", padx=14,
                                                                                              pady=(2, 10))

        def shown():
            return outer.winfo_exists() and tabs.select() == str(outer)

        def source_key(kind, name):
            return kind, name.lower()

        def load_bindings():
            ini = read_ini()
            state["lookup"] = {source_key(*source): action for action, sources in read_controls(ini).items()
                               for source in sources if source}
            state["walk_toggle"] = ini.get("walk_toggle", "0") == "1"
            try:
                state["walk_speed"] = min(max(float(ini.get("walk_speed", "0.75")), 0.1), 1.0)
            except ValueError:
                state["walk_speed"] = 0.75

        def key_press(event):
            name = key_from_event(event.keysym, event.keycode)
            if name:
                state["held"].add(source_key("key", name))
            return "break"    # no focus moves, no Space on a button, no Alt menu while trying keys

        def key_release(event):
            name = key_from_event(event.keysym, event.keycode)
            if name:
                state["held"].discard(source_key("key", name))
            return "break"

        def mouse(event, down):
            name = MOUSE_BUTTONS.get(event.num)
            if name:
                (state["held"].add if down else state["held"].discard)(source_key("mouse", name))
            view.canvas.focus_set()

        def wheel(event):
            state["flash"][source_key("mouse", "wheel_up" if event.delta > 0 else "wheel_down")] = time.monotonic() + 0.15

        canvas = view.canvas
        canvas.bind("<KeyPress>", key_press)
        canvas.bind("<KeyRelease>", key_release)
        canvas.bind("<ButtonPress>", lambda e: mouse(e, True))
        canvas.bind("<ButtonRelease>", lambda e: mouse(e, False))
        canvas.bind("<MouseWheel>", wheel)
        canvas.bind("<FocusOut>", lambda _: state["held"].clear())

        def axis(actions, negative, positive):
            return (positive in actions) - (negative in actions)

        def tick():
            state["job"] = None
            if not shown():
                return
            now = time.monotonic()
            state["flash"] = {s: until for s, until in state["flash"].items() if until > now}
            actions = {state["lookup"][s] for s in state["held"] | set(state["flash"]) if s in state["lookup"]}
            pad = state["reader"].state() if state["reader"] else None
            pressed, (lx, ly, rx, ry), (l2, r2) = (pad[1], pad[2], pad[3]) if pad else (set(), (0, 0, 0, 0), (0, 0))
            pressed = set(pressed) | (actions & {"cross", "circle", "square", "triangle", "l1", "r1", "l3", "r3",
                                                 "options", "touchpad_left", "touchpad_right", "up", "down", "left",
                                                 "right"})
            if "touchpad" in pressed:
                pressed |= {"touchpad_left", "touchpad_right"}
            if "share" in pressed:      # Back/View/Share: the right side of the touchpad (runtime_pad.c)
                pressed.add("touchpad_right")
            l2, r2 = max(l2, 1.0 if "l2" in actions else 0.0), max(r2, 1.0 if "r2" in actions else 0.0)
            lx, ly = lx + axis(actions, "ls_left", "ls_right"), ly + axis(actions, "ls_up", "ls_down")
            rx, ry = rx + axis(actions, "rs_left", "rs_right"), ry + axis(actions, "rs_up", "rs_down")
            walk_held = "walk" in actions
            if state["walk_toggle"]:
                if walk_held and not state["walk_was"]:
                    state["walking"] = not state["walking"]
            else:
                state["walking"] = walk_held
            state["walk_was"] = walk_held
            sticks = {}
            for side, x, y, limit in (("l", lx, ly, state["walk_speed"] if state["walking"] else 1.0), ("r", rx, ry, 1.0)):
                length = (x * x + y * y) ** 0.5
                scale = limit / length if length > limit else 1.0
                sticks[side] = (x * scale, y * scale)
            if "shake" in actions or "shake" in pressed:
                view.shake(0.1)
            view.show(pressed, sticks, {"l2": l2, "r2": r2}, state["walk_speed"] if state["walking"] else None,
                      connected=bool(pad))
            if state["reader"] is None or not state["reader"].ready:
                if sys.platform == "win32":
                    text = self.debug_text("Leitura do controle indisponível (SDL3.dll não encontrado).")
                else:
                    text = self.debug_text("Leitura do controle indisponível (biblioteca SDL3 não encontrada).")
            elif pad:
                text = self.debug_text("Controle conectado: {}").format(pad[0] or "?")
                if getattr(state["reader"], "through_map", False):
                    text += " (DirectInput)"
            else:
                text = self.debug_text("Nenhum controle conectado.")
            if status.cget("text") != text:
                status.config(text=text)
            state["job"] = outer.after(16, tick)

        def stop():
            if state["job"]:
                outer.after_cancel(state["job"])
                state["job"] = None
            if state["reader"]:
                state["reader"].close()
                state["reader"] = None
            state["held"].clear()

        def changed(_=None):
            if shown():
                load_bindings()
                if state["reader"] is None:
                    state["reader"] = GameReader(dinput.get())
                canvas.after_idle(canvas.focus_set)
                if state["job"] is None:
                    tick()
            else:
                stop()

        tabs.bind("<<NotebookTabChanged>>", changed, add="+")
        outer.after_idle(changed)
        outer.bind("<Destroy>", lambda e: stop() if e.widget is outer else None)

        def reset():
            vibration.set(True)
            save()
            self.aim_assist.set(True)
            self.save_aim_assist()
            flashlight.set(True)
            save_flashlight()
            dinput.set("1")
            save_dinput()
            icons.set("auto")
            write_ini({"prompts": "auto"})

        self.reset_link(outer, reset)
        window.pad_view, window.pad_state = view, state   # (tests)

    def open_dinput(self, parent):
        """The DirectInput controller's buttons and sticks (dinput_buttons, dinput_axes in tlou.ini): click
        a box, then press the controller's button or move its stick (Esc cancels, Delete clears)."""
        if getattr(self, "dinput_window", None) is not None and self.dinput_window.winfo_exists():
            self.dinput_window.lift()
            return
        self.dinput_window = window = tk.Toplevel(parent, bg=PANEL)
        window.title(self.debug_text("Remapear controle DirectInput"))
        window.geometry(f"560x{min(820, self.winfo_screenheight() - 80)}+{parent.winfo_rootx() + 60}+"
                        f"{max(0, parent.winfo_rooty() + 20)}")
        ini = read_ini()
        buttons = dinput_buttons(ini.get("dinput_buttons", ""))
        axes = dinput_axes(ini.get("dinput_axes", ""))
        reader = JoystickReader()
        state = {"capture": None, "base": None, "job": None}
        labels = {action: text for _, rows in CONTROLS for action, text, _ in rows}

        tk.Label(window, text=self.debug_text("Clique numa caixa e aperte o botão do controle, ou mova o stick. "
                                              "Esc cancela, Delete limpa. O direcional do controle é sempre o "
                                              "direcional."),
                 bg=PANEL, fg=MUTED, font=("Segoe UI", 9), wraplength=500, justify="left").pack(anchor="w", padx=14,
                                                                                                pady=(10, 4))
        status = tk.Label(window, bg=PANEL, fg=TEXT, font=("Segoe UI", 9), wraplength=500, justify="left")
        status.pack(anchor="w", padx=14)
        live = tk.Label(window, bg=PANEL, fg=MUTED, font=("Consolas", 9), justify="left")
        live.pack(anchor="w", padx=14, pady=(2, 6))
        body = tk.Frame(window, bg=PANEL)
        body.pack(fill="both", expand=True, padx=14)
        boxes, names = {}, {}

        # L2 and R2 take a button or a trigger axis (dinput_axes 4 and 5): many pads have analog triggers.
        # The shake takes a button or an axis that moves when the controller is shaken (dinput_axes 6).
        trigger_axes = DINPUT_AXIS_ACTIONS
        shake_seen = ShakeDetector(2.5)
        motion_seen = ShakeDetector(1.2)

        def box_text(key):
            if state["capture"] == key:
                if key[0] == "axis":
                    return self.debug_text("Mova o stick…")
                if key[1] == "shake":
                    return self.debug_text("Aperte um botão ou mexa o eixo…")
                return self.debug_text("Aperte um botão ou gatilho…" if key[1] in trigger_axes else
                                       "Aperte um botão…")
            if key[0] == "button":
                if key[1] in trigger_axes and axes[trigger_axes[key[1]]] >= 0:
                    return self.debug_text("Eixo {}").format(axes[trigger_axes[key[1]]])
                index = buttons.get(key[1])
                if index is None and key[1] in DINPUT_DPAD:
                    return self.debug_text("Direcional (hat)")
                return "—" if index is None else self.debug_text("Botão {}").format(index)
            index = axes[key[1]]
            return "—" if index < 0 else self.debug_text("Eixo {}").format(index)

        def show():
            for key, box in boxes.items():
                box.config(text=box_text(key), fg=ACCENT if state["capture"] == key else TEXT)

        def save():
            write_ini({"dinput_buttons": dinput_buttons_text(buttons), "dinput_axes": ",".join(map(str, axes))})
            show()

        def start(key):
            state["capture"] = None if state["capture"] == key else key
            state["base"] = None   # taken at the next read
            show()
            window.focus_set()

        def row(parent_frame, key, text):
            line = tk.Frame(parent_frame, bg=PANEL)
            line.pack(fill="x", pady=1)
            names[key] = tk.Label(line, text=self.debug_text(text), width=30, anchor="w", bg=PANEL, fg=TEXT,
                                  font=("Segoe UI", 10))
            names[key].pack(side="left")
            boxes[key] = tk.Button(line, width=18, command=lambda: start(key), bg=BG, fg=TEXT, bd=0, cursor="hand2",
                                   activebackground="#222", activeforeground=ACCENT, font=("Segoe UI", 9), takefocus=0)
            boxes[key].pack(side="left")

        self.group(body, "Botões")
        for action in DINPUT_ACTIONS:
            if action not in DINPUT_DPAD:
                row(body, ("button", action), labels[action])
        self.group(body, "Direcional")
        for action in DINPUT_DPAD:
            row(body, ("button", action), labels[action])
        self.group(body, "Sticks")
        for i, text in enumerate(DINPUT_STICKS[:4]):
            row(body, ("axis", i), text)

        def key(event):
            capture = state["capture"]
            if not capture:
                return
            if event.keysym == "Escape":
                state["capture"] = None
                show()
            elif event.keysym == "Delete":
                if capture[0] == "button":
                    buttons.pop(capture[1], None)
                    if capture[1] in trigger_axes:
                        axes[trigger_axes[capture[1]]] = -1
                else:
                    axes[capture[1]] = -1
                state["capture"] = None
                save()

        window.bind("<Key>", key)

        def tick():
            state["job"] = None
            if not window.winfo_exists():
                return
            read = reader.state() if reader.ready else None
            if not reader.ready:
                status.config(text=self.debug_text("Leitura do controle indisponível (SDL3.dll não encontrado)."))
            elif read is None:
                status.config(text=self.debug_text("Nenhum controle conectado."))
                live.config(text="")
            else:
                name, mapped, values, pressed, hat = read
                # A recognized controller's accelerometer: shaken, the game already counts the shake
                # (runtime_pad.c), so there is nothing to map. Said only once a shake was seen: some
                # clones report a sensor that never moves.
                motion_shaking = reader.motion is not None and motion_seen.update(reader.motion)
                if motion_shaking:
                    state["motion_ok"] = True
                    if state["capture"] == ("button", "shake"):
                        state["capture"] = None
                        show()
                note = self.debug_text("O jogo reconhece este controle: o mapeamento só vale para ele com \"Todos "
                                       "os controles\".") if mapped else ""
                if state.get("motion_ok"):
                    note += "\n" + self.debug_text("Sensor de movimento funcionando: agitar o controle já conserta a "
                                                   "lanterna no jogo, sem mapear nada (menos com \"Todos os "
                                                   "controles\").")
                status.config(text=f"{name}  ({len(values)} {self.debug_text('eixos')}, "
                                   f"{reader_buttons(read)} {self.debug_text('botões')})\n{note}".strip())
                live.config(text=self.debug_text("Apertados agora: {}").format(
                    " ".join(map(str, sorted(pressed))) or "—") + "\n" +
                    "  ".join(f"{i}:{v:+.2f}" for i, v in enumerate(values)))
                hat_actions = {a for bit, a in ((1, "up"), (2, "right"), (4, "down"), (8, "left")) if hat & bit}
                for action in DINPUT_ACTIONS:
                    index = buttons.get(action)
                    lit = (index is not None and index in pressed) or action in hat_actions
                    if action == "shake" and motion_shaking:
                        lit = True
                    if action in trigger_axes:
                        axis_index = axes[trigger_axes[action]]
                        if not 0 <= axis_index < len(values):
                            pass
                        elif action == "shake":   # lit while the axis swings as the game counts a shake
                            lit = shake_seen.update(values[axis_index]) or lit
                        else:   # a trigger may rest at -1: it lights up past the middle
                            lit = lit or values[axis_index] > 0.2
                    names[("button", action)].config(fg=ACCENT if lit else TEXT)
                for i, index in enumerate(axes[:4]):
                    moved = 0 <= index < len(values) and abs(values[index]) > 0.5
                    names[("axis", i)].config(fg=ACCENT if moved else TEXT)
                capture = state["capture"]
                if capture:
                    if state["base"] is None:
                        state["base"] = (set(pressed), list(values))
                        state["hat"] = hat
                    held, rest = state["base"]
                    if capture[0] == "button" and capture[1] in DINPUT_DPAD and hat and hat != state["hat"]:
                        # The hat: the d-pad direction comes from it again (no button).
                        buttons.pop(capture[1], None)
                        state["capture"] = None
                        save()
                        capture = None
                    state["hat"] = hat
                if capture:
                    if capture[0] == "button":
                        state["base"] = (held & pressed, rest)   # buttons held at the click count once released
                        fresh = sorted(pressed - held)
                        moves = [(abs(v - rest[i]), i) for i, v in enumerate(values) if i < len(rest)]
                        if fresh:
                            for action in [a for a, i in buttons.items() if i == fresh[0]]:
                                del buttons[action]
                            buttons[capture[1]] = fresh[0]
                            if capture[1] in trigger_axes:
                                axes[trigger_axes[capture[1]]] = -1
                            state["capture"] = None
                            save()
                        elif capture[1] in trigger_axes and moves and max(moves)[0] > 0.6:
                            # An analog trigger: its axis, and no button.
                            axes[trigger_axes[capture[1]]] = max(moves)[1]
                            buttons.pop(capture[1], None)
                            state["capture"] = None
                            save()
                    else:
                        moves = [(abs(v - rest[i]), i) for i, v in enumerate(values) if i < len(rest)]
                        if moves and max(moves)[0] > 0.6:
                            axes[capture[1]] = max(moves)[1]
                            state["capture"] = None
                            save()
            state["job"] = window.after(30, tick)

        def reader_buttons(read):
            return PadReader.sdl.SDL_GetNumJoystickButtons(reader.stick) if reader.stick else len(read[3])

        def reset():
            buttons.clear()
            buttons.update(dinput_buttons(""))
            axes[:] = DINPUT_DEFAULT_AXES
            state["capture"] = None
            save()

        def closed(event):
            if event.widget is window:
                if state["job"]:
                    window.after_cancel(state["job"])
                reader.close()

        window.bind("<Destroy>", closed, add="+")
        self.reset_link(window, reset)
        show()
        tick()

    def keys_tab(self, window, tabs):
        """Two keys or mouse buttons per action: click a box, then press it (Esc cancels, Delete clears)."""
        outer, body = self.scroll_area(tabs, self.debug_text("Teclado e mouse"), self.debug_text(
            "Clique numa caixa e pressione a tecla ou o botão do mouse. Esc cancela, Delete limpa.\n"
            "Movimento e câmera aceitam só teclas. Vale na próxima vez que o jogo abrir."))
        bindings = read_controls(read_ini())
        keys_only = {action for _, rows in CONTROLS for action, _, only in rows if only}
        boxes = {}
        capture = []   # [action, slot] while a box waits for its key or button

        def show():
            for (action, slot), box in boxes.items():
                source = bindings[action][slot]
                if source is None:
                    box.config(text="—", fg=MUTED)
                else:
                    kind, name = source
                    box.config(text=self.debug_text(MOUSE_NAMES[name] if kind == "mouse" else key_label(name)), fg=TEXT)

        def assign(source):
            action, slot = capture
            capture.clear()
            if source is not None:   # a key or button does one thing: it leaves the action that had it
                same = (source[0], source[1].lower())
                for sources in bindings.values():
                    sources[:] = [None if s and (s[0], s[1].lower()) == same else s for s in sources]
            bindings[action][slot] = source
            write_ini(dict(zip(("key_map", "mouse_map"), control_maps(bindings))))
            show()

        def press_box(event, action, slot):
            if capture:
                return press_mouse(MOUSE_BUTTONS.get(event.num))
            if event.num == 1:
                capture[:] = [action, slot]
                boxes[action, slot].config(text=self.debug_text("Pressione..."), fg=ACCENT)
                boxes[action, slot].focus_set()
            return "break"

        def press_mouse(name):
            if not capture:
                return None
            if name is not None and capture[0] not in keys_only:
                assign(("mouse", name))
            return "break"

        def press_key(event):
            if not capture:
                return None
            if event.keysym == "Escape":
                capture.clear()
                show()
            elif event.keysym == "Delete":
                assign(None)
            else:
                name = key_from_event(event.keysym, event.keycode)
                if name:
                    assign(("key", name))
            return "break"

        for title, rows in CONTROLS:
            self.group(body, title)
            for action, text, _ in rows:
                row = tk.Frame(body, bg=PANEL)
                row.pack(anchor="w", pady=1)
                tk.Label(row, text=self.debug_text(text), width=32, anchor="w", bg=PANEL, fg=TEXT,
                         font=("Segoe UI", 10)).pack(side="left")
                for slot in range(CONTROL_SLOTS):
                    box = tk.Label(row, width=26, bg=BG, fg=TEXT, font=("Segoe UI", 9), cursor="hand2", pady=2,
                                   highlightthickness=1, highlightbackground="#2c2c2c")
                    box.pack(side="left", padx=(6, 0))
                    box.bind("<ButtonPress>", lambda e, a=action, s=slot: press_box(e, a, s))
                    boxes[action, slot] = box
        window.bind("<KeyPress>", press_key)
        window.bind("<ButtonPress>", lambda e: press_mouse(MOUSE_BUTTONS.get(e.num)))
        window.bind("<MouseWheel>", lambda e: press_mouse("wheel_up" if e.delta > 0 else "wheel_down"))
        walk_toggle, walk_speed, save_walk = self.walk_options(body)

        def reset():
            capture.clear()
            write_ini({"key_map": "", "mouse_map": ""})
            bindings.clear()
            bindings.update(read_controls({}))
            walk_toggle.set(0)
            walk_speed.set(75)
            save_walk()
            show()

        self.reset_link(outer, reset)
        show()
        window.press_key, window.press_box = press_key, press_box   # (tests)

    def walk_options(self, body):
        """The walk key (runtime_pad.c "walk"): held or toggled by each press (walk_toggle), and how far
        the left stick goes while walking (walk_speed). Returns the variables and their save."""
        ini = read_ini()
        try:
            speed = round(float(ini.get("walk_speed", "0.75")) * 100)
        except ValueError:
            speed = 75
        toggle = tk.IntVar(value=1 if ini.get("walk_toggle", "0") == "1" else 0)
        speed = tk.IntVar(value=min(max(speed, 10), 100))
        pending = []

        def save():
            write_ini({"walk_toggle": toggle.get(), "walk_speed": f"{speed.get() / 100:.2f}"})

        def save_later(_=None):   # the slider writes once it rests
            for job in pending:
                self.after_cancel(job)
            pending[:] = [self.after(300, save)]

        self.group(body, "Tecla de andar")
        for value, text in ((0, "Segurar a tecla"), (1, "Alternar ao apertar")):
            tk.Radiobutton(body, text=self.debug_text(text), variable=toggle, value=value, command=save, bg=PANEL,
                           fg=TEXT, selectcolor=BG, activebackground=PANEL, activeforeground=TEXT,
                           font=("Segoe UI", 10), bd=0, highlightthickness=0, anchor="w").pack(anchor="w")
        self.group(body, "Velocidade ao andar (quanto o analógico esquerdo vai)")
        row = tk.Frame(body, bg=PANEL)
        row.pack(anchor="w")
        tk.Scale(row, from_=10, to=100, resolution=5, orient="horizontal", length=420, variable=speed,
                 showvalue=False, command=save_later, bg=PANEL, fg=TEXT, troughcolor=BG, activebackground=ACCENT,
                 highlightthickness=0, bd=0).pack(side="left")
        tk.Label(row, textvariable=speed, width=5, anchor="e", bg=PANEL, fg=TEXT, font=("Segoe UI", 10)).pack(side="left")
        tk.Label(row, text="%", bg=PANEL, fg=MUTED, font=("Segoe UI", 10)).pack(side="left")
        return toggle, speed, save

    def mouse_tab(self, tabs):
        outer, body = self.scroll_area(tabs, self.debug_text("Mouse"), self.debug_text("Vale na próxima vez que o jogo abrir."))
        ini = read_ini()

        def percent(key, default=1.0):
            try:
                return round(float(ini.get(key, str(default))) * 100)
            except ValueError:
                return round(default * 100)

        enabled = tk.BooleanVar(value=ini.get("mouse", "1") != "0")
        invert = tk.BooleanVar(value=ini.get("mouse_invert", "0") == "1")
        invert_x = tk.BooleanVar(value=ini.get("mouse_invert_x", "0") == "1")
        sens, aim = tk.IntVar(value=percent("mouse_sens")), tk.IntVar(value=percent("mouse_aim_sens"))
        scope = tk.IntVar(value=percent("mouse_scope_sens"))
        scope_on = tk.BooleanVar(value=ini.get("mouse_scope_on", "1") != "0")
        push_classic = tk.BooleanVar(value=ini.get("push_steer_classic", "0") == "1")
        pending = []

        def save():
            write_ini({"mouse": int(enabled.get()), "mouse_sens": f"{sens.get() / 100:.2f}",
                       "mouse_aim_sens": f"{aim.get() / 100:.2f}", "mouse_scope_sens": f"{scope.get() / 100:.2f}",
                       "mouse_scope_on": int(scope_on.get()),
                       "mouse_invert": int(invert.get()),
                       "mouse_invert_x": int(invert_x.get()), "push_steer_classic": int(push_classic.get())})

        def save_later(_=None):   # a slider writes once it rests
            for job in pending:
                self.after_cancel(job)
            pending[:] = [self.after(300, save)]

        tk.Frame(body, bg=PANEL, height=6).pack()
        self.option(body, "Usar o mouse", enabled, save)
        for text, variable, bottom, top in (("Sensibilidade do mouse", sens, 10, 500), ("Sensibilidade ao mirar", aim, 10, 500),
                                            ("Sensibilidade com luneta", scope, 10, 200)):
            self.group(body, text)
            row = tk.Frame(body, bg=PANEL)
            row.pack(anchor="w")
            tk.Scale(row, from_=bottom, to=top, resolution=5, orient="horizontal", length=420, variable=variable,
                     showvalue=False, command=save_later, bg=PANEL, fg=TEXT, troughcolor=BG, activebackground=ACCENT,
                     highlightthickness=0, bd=0).pack(side="left")
            tk.Label(row, textvariable=variable, width=5, anchor="e", bg=PANEL, fg=TEXT, font=("Segoe UI", 10)).pack(side="left")
            tk.Label(row, text="%", bg=PANEL, fg=MUTED, font=("Segoe UI", 10)).pack(side="left")
        self.option(body, "Sensibilidade própria com luneta", scope_on, save)
        tk.Label(body, text=self.debug_text("Desligada: a luneta usa a mesma sensibilidade de quando se mira."),
                 bg=PANEL, fg=MUTED, font=("Segoe UI", 9), wraplength=520, justify="left").pack(anchor="w", padx=(22, 0))
        tk.Frame(body, bg=PANEL, height=8).pack()
        self.option(body, "Inverter eixo vertical", invert, save)
        self.option(body, "Inverter eixo horizontal", invert_x, save)
        tk.Frame(body, bg=PANEL, height=8).pack()
        # GitHub #211: off (default) = Part I style free camera while pushing (src/runtime_mouselook.c).
        self.option(body, "Direção antiga de pallets e lixeiras", push_classic, save)
        tk.Label(body, text=self.debug_text("Ligada: ao empurrar, o mouse vira o objeto e a câmera o segue (como antes). "
                                            "Desligada: a câmera fica livre e o objeto vira para onde ela olha, como no Part I."),
                 bg=PANEL, fg=MUTED, font=("Segoe UI", 9), wraplength=520, justify="left").pack(anchor="w", padx=(22, 0))
        tk.Frame(body, bg=PANEL, height=8).pack()
        self.option(body, "Assistência de mira", self.aim_assist, self.save_aim_assist)
        tk.Label(body, text=self.debug_text("Desligada: o jogo não ajuda a mira a seguir os inimigos. "
                                            "Vale na próxima vez que o jogo abrir."),
                 bg=PANEL, fg=MUTED, font=("Segoe UI", 9), wraplength=520, justify="left").pack(anchor="w", padx=(22, 0))

        def reset():
            enabled.set(True)
            invert.set(False)
            invert_x.set(False)
            push_classic.set(False)
            sens.set(100)
            aim.set(100)
            scope.set(100)
            scope_on.set(True)
            save()

        self.reset_link(outer, reset)

    def save_post_effects(self):
        """Only this key: the game writes the file too (PC SETTINGS), so the launcher's other
        saves leave it alone."""
        write_ini({"post_effects_off": ",".join(n for n in POST_EFFECTS if n in self.post_off) or "none"})
        self.save()

    def open_post_effects(self):
        """The post-processing effects, one switch each (ticked: the game draws it)."""
        if self.post_window is not None and self.post_window.winfo_exists():
            self.post_window.lift()
            return
        self.post_window = window = tk.Toplevel(self, bg=BG)
        window.title(self.t("post_effects").rstrip("."))
        window.resizable(False, False)
        window.geometry(f"+{self.winfo_rootx() + 60}+{self.winfo_rooty() + 90}")
        # The game may have changed them (PC SETTINGS) since the launcher started.
        self.post_off = post_effects_off(read_ini(), self.switches())
        tk.Label(window, text=self.t("post_note"), bg=BG, fg=MUTED, font=("Segoe UI", 9), justify="left",
                 wraplength=420).grid(row=0, column=0, sticky="w", padx=16, pady=(14, 6))
        window.switches = {}
        for row, name in enumerate(POST_EFFECTS, start=1):
            variable = tk.BooleanVar(value=name not in self.post_off)

            def changed(name=name, variable=variable):
                if variable.get():
                    self.post_off.discard(name)
                else:
                    self.post_off.add(name)
                self.save_post_effects()

            tk.Checkbutton(window, text=self.t("post_" + name), variable=variable, command=changed, bg=BG, fg=TEXT,
                           selectcolor=PANEL, activebackground=BG, activeforeground=TEXT, font=("Segoe UI", 10), bd=0,
                           highlightthickness=0, anchor="w").grid(row=row, column=0, sticky="w", padx=16)
            window.switches[name] = variable    # (tests)
        tk.Frame(window, bg=BG, height=12).grid(row=len(POST_EFFECTS) + 1, column=0)

    def open_light_options(self):
        """The PS4 Pro's shadows, the camera-ray volumetric light and the extra shadows, each with
        what it does (the main screen's info texts) under it."""
        if self.light_window is not None and self.light_window.winfo_exists():
            self.light_window.lift()
            return
        self.light_window = window = tk.Toplevel(self, bg=BG)
        window.title(self.t("light_options").rstrip("."))
        window.resizable(False, False)
        window.geometry(f"+{self.winfo_rootx() + 60}+{self.winfo_rooty() + 90}")
        tk.Label(window, text=self.t("light_note"), bg=BG, fg=MUTED, font=("Segoe UI", 9), justify="left",
                 wraplength=460).grid(row=0, column=0, sticky="w", padx=16, pady=(14, 6))
        infos = INFO_TEXT.get(self.language, INFO_TEXT["en"])
        variables = {"pro_shadows": self.pro_shadows, "volumetric_rays": self.volumetric_rays,
                     "extra_shadows": self.extra_shadows}
        for index, name in enumerate(LIGHT_OPTIONS):
            tk.Checkbutton(window, text=self.t(name), variable=variables[name], command=self.save, bg=BG, fg=TEXT,
                           selectcolor=PANEL, activebackground=BG, activeforeground=TEXT, font=("Segoe UI", 10), bd=0,
                           highlightthickness=0, anchor="w").grid(row=1 + 2 * index, column=0, sticky="w", padx=16,
                                                                  pady=(6, 0))
            tk.Label(window, text=infos.get(name) or INFO_TEXT["en"].get(name, ""), bg=BG, fg=MUTED,
                     font=("Segoe UI", 9), justify="left", wraplength=460).grid(row=2 + 2 * index, column=0,
                                                                                sticky="w", padx=(40, 16))
        window.switches = variables    # (tests)
        tk.Frame(window, bg=BG, height=12).grid(row=2 + 2 * len(LIGHT_OPTIONS), column=0)

    def open_folders(self):
        if self.folders_window is not None and self.folders_window.winfo_exists():
            self.folders_window.lift()
            return
        self.folders_window = window = tk.Toplevel(self, bg=BG)
        window.title(self.t("folders"))
        window.resizable(False, False)
        window.geometry(f"+{self.winfo_rootx() + 60}+{self.winfo_rooty() + 90}")
        window.columnconfigure(0, weight=1)
        for row, (key, (text, default)) in enumerate(FOLDERS.items()):
            self.folder_row(window, row, key, text, default)
        tk.Label(window, text=self.t("folders_note"), bg=BG, fg=MUTED, font=("Segoe UI", 9), justify="left",
                 wraplength=640).grid(row=len(FOLDERS), column=0, columnspan=3, sticky="w", padx=16, pady=(4, 14))

    def folder_row(self, window, row, key, text, default):
        area = tk.Frame(window, bg=BG)
        area.grid(row=row, column=0, sticky="ew", padx=16, pady=(12, 4))
        area.columnconfigure(0, weight=1)
        tk.Label(area, text=text and self.t(text), bg=BG, fg=ACCENT, font=("Segoe UI Semibold", 9)).grid(row=0, column=0, sticky="w")
        shown = tk.StringVar(value=self.folders.get(key) or str(default))
        tk.Entry(area, textvariable=shown, state="readonly", readonlybackground=PANEL, fg=TEXT, bd=0, width=70,
                 font=("Segoe UI", 10)).grid(row=1, column=0, sticky="ew", ipady=4)
        error = tk.Label(area, bg=BG, fg=ERROR, font=("Segoe UI", 9), justify="left", wraplength=560)
        error.grid(row=2, column=0, sticky="w")

        def change(value):
            if key == "game" and value and not (Path(value) / "eboot.bin").is_file():
                error.config(text=self.t("no_eboot"), fg=ERROR)
                return
            error.config(text="", fg=ERROR)
            if value:
                self.folders[key] = value
            else:
                self.folders.pop(key, None)
            shown.set(value or str(default))
            self.save()
            if key == "game":
                self.art = load_art(self.WIDTH, self.HEIGHT, game_folder(self.folders))
                self.set_icon()
                self.build()
            if key == "game" and getattr(window, "game_status", None):
                window.game_status()

        if key == "game":
            status = tk.Label(area, font=("Segoe UI Semibold", 9), bg=BG, justify="left", wraplength=560)
            status.grid(row=3, column=0, columnspan=3, sticky="w", pady=(2, 0))

            def game_status():
                """Green when the game's executable is 1.11's or update 1.11 sits next to it, else red."""
                found = game_has_update(self.folders)
                status.config(text=self.t("game_update_found" if found else "game_update_missing"),
                              fg=OK if found else ERROR)

            window.game_status = game_status
            game_status()

        def browse():
            chosen = filedialog.askdirectory(parent=window, initialdir=shown.get())
            if chosen:
                change(str(Path(chosen)))

        def clear():
            if game_running():
                error.config(text=self.t("clear_running"), fg=ERROR)
                return
            entries = cache_entries(shown.get())
            if not entries:
                error.config(text=self.t("clear_empty"), fg=MUTED)
                return
            if not messagebox.askyesno(self.t("cache_folder"), self.t("clear_confirm"), parent=window):
                return
            ok = recycle(entries)
            error.config(text=self.t("clear_done" if ok else "clear_failed"), fg=MUTED if ok else ERROR)

        buttons = [(self.t("browse"), browse), (self.t("default_folder"), lambda: change(""))]
        if key == "cache":
            buttons.append((self.t("clear_cache"), clear))
        for column, (label, command) in enumerate(buttons):
            tk.Button(area, text=label, command=command, bg=PANEL, fg=TEXT, bd=0, cursor="hand2", activebackground="#222",
                      activeforeground=ACCENT, font=("Segoe UI", 9), padx=10).grid(row=1, column=column + 1, padx=(6, 0), ipady=2)
        area.change = change    # (tests)

    def open_log(self):
        if LOG.is_file():
            if sys.platform == "win32":
                os.startfile(LOG)
            else:
                try:
                    subprocess.Popen(["xdg-open", str(LOG)], stdout=subprocess.DEVNULL,
                                     stderr=subprocess.DEVNULL)
                except OSError:
                    pass   # no xdg-open (a bare console): the log stays at analysis/tlou/boot.log


def main():
    seconds = 0
    if "--seconds" in sys.argv:
        seconds = int(sys.argv[sys.argv.index("--seconds") + 1])
    app = Launcher(seconds)
    if "--close-after" in sys.argv:
        app.after(int(sys.argv[sys.argv.index("--close-after") + 1]) * 1000, app.destroy)
    app.mainloop()


if __name__ == "__main__":
    main()
