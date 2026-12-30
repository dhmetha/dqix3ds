"""The desktop window (Tkinter, shipped with Python on Windows, macOS and Linux): choose your ROM,
build the application, then put it on the console.

    python dqix3ds.py gui        (or double-click dqix3ds_gui.pyw)

The build runs `python dqix3ds.py build <rom>` in a child process and shows its output. By
default the window then says which files to copy to the SD card, and where: it opens no
network port and touches no network. Only if the user asks (a button) does it serve the .cia
on the local network, for FBI's Remote Install (QR code, or the address sent to the console),
and receive the console's diagnostic reports (reports.py), until the user goes back or closes
the window.
"""

from __future__ import annotations

import json
import os
import queue
import re
import signal
import subprocess
import sys
import threading
import time
import tkinter as tk
import webbrowser
from pathlib import Path
from tkinter import filedialog, messagebox, ttk
from tkinter.scrolledtext import ScrolledText

from . import netinstall, reports, versions
from .cia import pc_language
from .qr import qr_matrix

REPO_ROOT = Path(__file__).resolve().parents[2]
SETTINGS = REPO_ROOT / "build" / "gui.json"
BANNER_CHOICES = {  # build --banner
    "Décor et titre de ta ROM en 3D (jour)": "jeu",
    "Décor et titre de ta ROM en 3D (soir)": "jeu-soir",
    "Décor et titre de ta ROM en 3D (nuit)": "jeu-nuit",
    "Écran titre de ta ROM à plat (jour)": "jour",
    "Écran titre de ta ROM à plat (soir)": "soir",
    "Écran titre de ta ROM à plat (nuit)": "nuit",
}
BANNER_LANGUAGES = {"fr": "français", "en": "anglais", "de": "allemand", "it": "italien", "es": "espagnol"}
KOFI_URL = "https://ko-fi.com/dhmetha"   # opened in the browser only on a click

# Progress of the build: where each step starts (percent); the compilation goes by Ninja's [n/m].
STEPS = [("Vérification de la ROM", 0), ("Extraction", 2), ("Traduction", 5), ("Icône", 14), ("Compilation", 15),
         ("Application à installer", 92), ("Dossier", 99)]
COMPILE_START, COMPILE_END = 15, 92
NINJA_RE = re.compile(r"^\[(\d+)/(\d+)\]")

SD_BUILD = REPO_ROOT / "build" / "sd"     # laid out like the SD card (build.py)


def sd_files(version: versions.Version) -> list[tuple[str, str]]:
    """What to copy to the SD card for this version of the game: path in build/sd (= path on the
    card), and when. Each version has its own folder and .cia (config/game.toml)."""
    cia = version.sd_cia.as_posix()
    return [
        (cia, f"à chaque nouvelle version, puis dans FBI : SD > cias > {version.sd_cia.name} > Install CIA"),
        (f"{version.sd_dir.as_posix()}/dqix.nds", "une seule fois : ta ROM, sous ce nom (le jeu lit ses données dedans)"),
    ]


def _mode_text(version: versions.Version) -> str:
    """", mode debug" if the version's latest build is the debug one (build --debug)."""
    from .build import last_build_is_debug
    return ", mode debug" if last_build_is_debug(version) else ""


def _python_for_children() -> str:
    """python.exe rather than pythonw.exe on Windows: a console program, so that the compilers it
    starts share its hidden console instead of opening windows."""
    exe = Path(sys.executable)
    if os.name == "nt" and exe.name.lower() == "pythonw.exe" and exe.with_name("python.exe").is_file():
        return str(exe.with_name("python.exe"))
    return str(exe)


def _rom_looks_right(path: str) -> str | None:
    """None if the file is a version of Dragon Quest IX the project knows by its header, else why not."""
    try:
        with open(path, "rb") as f:
            f.read(0x10)
    except OSError as e:
        return f"illisible ({e.strerror})"
    if versions.rom_version(Path(path)) is None:
        return f"ce n'est pas Dragon Quest IX (version {versions.names()})"
    return None


class App:
    def __init__(self, root: tk.Tk):
        self.root = root
        self.events: queue.Queue = queue.Queue()
        self.proc: subprocess.Popen | None = None
        self.server: netinstall.CiaServer | None = None   # only in the Wi-Fi mode
        self.receiver: reports.ReportReceiver | None = None   # idem: the console's reports
        self.addresses: list[str] = []                   # asked for only in the Wi-Fi mode
        self.settings = self._load_settings()

        root.title("Dragon Quest IX pour 3DS - dqix3ds")
        root.minsize(720, 600)
        root.protocol("WM_DELETE_WINDOW", self.on_close)
        pad = {"padx": 10, "pady": 6}

        # 1. ROM
        f1 = ttk.LabelFrame(root, text=" 1. Ta ROM ")
        f1.pack(fill="x", **pad)
        self.rom_var = tk.StringVar(value=self.settings.get("rom") or self._guess_rom())
        row = ttk.Frame(f1)
        row.pack(fill="x", padx=8, pady=(6, 2))
        ttk.Entry(row, textvariable=self.rom_var).pack(side="left", fill="x", expand=True)
        ttk.Button(row, text="Choisir…", command=self.choose_rom).pack(side="left", padx=(6, 0))
        self.rom_status = ttk.Label(f1, foreground="gray")
        self.rom_status.pack(anchor="w", padx=8, pady=(0, 6))
        self.rom_var.trace_add("write", lambda *a: self.check_rom())

        # 2. Build
        f2 = ttk.LabelFrame(root, text=" 2. Fabriquer l'application ")
        f2.pack(fill="both", expand=True, **pad)
        row = ttk.Frame(f2)
        row.pack(fill="x", padx=8, pady=6)
        self.build_button = ttk.Button(row, text="Fabriquer", command=self.toggle_build)
        self.build_button.pack(side="left")
        self.progress = ttk.Progressbar(row, maximum=100)
        self.progress.pack(side="left", fill="x", expand=True, padx=8)
        self.step_label = ttk.Label(row, text="", width=28)
        self.step_label.pack(side="left")
        # The debug build (build --debug): unticked at each start, the application is the game alone
        self.debug_var = tk.BooleanVar(value=False)
        row = ttk.Frame(f2)
        row.pack(fill="x", padx=8, pady=(0, 6))
        self.debug_box = ttk.Checkbutton(row, text="Mode debug", variable=self.debug_var)
        self.debug_box.pack(side="left")
        ttk.Label(row, foreground="gray", text=(
            "rapports et journal sur la carte SD, captures, liaison Wi-Fi avec le PC, images par seconde "
            "à l'écran (pour la mise au point ; décoché : le jeu seul)")).pack(side="left", padx=(6, 0))
        # What the HOME Menu shows (build --banner)
        row = ttk.Frame(f2)
        row.pack(fill="x", padx=8, pady=(0, 6))
        ttk.Label(row, text="Image du menu HOME").pack(side="left")
        chosen = self.settings.get("banner")
        self.banner_var = tk.StringVar(value=chosen if chosen in BANNER_CHOICES else next(iter(BANNER_CHOICES)))
        self.banner_box = ttk.Combobox(row, textvariable=self.banner_var, values=list(BANNER_CHOICES), state="readonly",
                                       width=44)
        self.banner_box.pack(side="left", padx=(6, 0))
        ttk.Label(row, text="Titre en").pack(side="left", padx=(12, 0))
        chosen = self.settings.get("banner_lang") or pc_language()
        self.banner_lang_var = tk.StringVar(value=BANNER_LANGUAGES.get(chosen, BANNER_LANGUAGES["en"]))
        self.banner_lang_box = ttk.Combobox(row, textvariable=self.banner_lang_var, state="readonly", width=10,
                                            values=list(BANNER_LANGUAGES.values()))
        self.banner_lang_box.pack(side="left", padx=(6, 0))
        self.log = ScrolledText(f2, height=9, font="TkFixedFont", state="disabled", wrap="none")
        self.log.pack(fill="both", expand=True, padx=8, pady=(0, 8))
        self.log.tag_configure("error", foreground="#c00000")
        self.log.tag_configure("step", foreground="#0050a0")

        # 3. To the console: copy to the SD card (default), or over Wi-Fi if asked
        self.f3 = ttk.LabelFrame(root, text=" 3. Mettre le jeu sur la console ")
        self.f3.pack(fill="x", **pad)
        self._make_sd_panel()
        self._make_net_panel()
        self.show_sd_panel()

        support = ttk.Label(root, text="Soutenir le développement de dqix3ds sur Ko-fi", foreground="#0050a0",
                            cursor="hand2", font=("TkDefaultFont", 9, "underline"))
        support.pack(side="bottom", anchor="e", padx=10, pady=(0, 6))
        support.bind("<Button-1>", lambda e: webbrowser.open(KOFI_URL))

        self.check_rom()
        self.root.after(100, self.poll)

    def _make_sd_panel(self) -> None:
        p = self.sd_panel = ttk.Frame(self.f3)
        ttk.Label(p, wraplength=690, justify="left", text=(
            "Copie ces fichiers sur la carte SD de la console, à ces emplacements. Le dossier build/sd reproduit "
            "la carte : tu peux aussi copier tout son contenu à la racine de la carte.")).pack(anchor="w")
        table = ttk.Frame(p)
        table.pack(fill="x", pady=(8, 0))
        bold = ("TkDefaultFont", 9, "bold")
        for c, head in enumerate(("Sur la carte SD", "Fichier sur ce PC", "Quand")):
            ttk.Label(table, text=head, font=bold).grid(row=0, column=c, sticky="w", padx=(0, 14), pady=(0, 4))
        self.sd_status = []   # per file: (place on the card, status, when): they follow the ROM's version
        for r in range(1, 3):
            place = ttk.Label(table, font="TkFixedFont")
            place.grid(row=r, column=0, sticky="nw", padx=(0, 14), pady=2)
            status = ttk.Label(table, justify="left")
            status.grid(row=r, column=1, sticky="nw", padx=(0, 14), pady=2)
            when = ttk.Label(table, wraplength=260, justify="left")
            when.grid(row=r, column=2, sticky="nw", pady=2)
            self.sd_status.append((place, status, when))
        row = ttk.Frame(p)
        row.pack(fill="x", pady=(10, 0))
        ttk.Button(row, text="Ouvrir le dossier build/sd", command=self.open_sd_folder).pack(side="left")
        ttk.Button(row, text="Installer par le Wi-Fi (QR code)…", command=self.show_net_panel).pack(side="right")

    def _make_net_panel(self) -> None:
        p = self.net_panel = ttk.Frame(self.f3)
        top = ttk.Frame(p)
        top.pack(fill="x")
        ttk.Label(top, wraplength=520, justify="left", foreground="#0050a0", text=(
            "Partage Wi-Fi actif : ce PC sert le .cia sur ton réseau local, et seulement lui, et reçoit les "
            "rapports de la console, tant que ce mode est ouvert.")).pack(side="left", anchor="w")
        ttk.Button(top, text="Arrêter le partage", command=self.show_sd_panel).pack(side="right")
        body = ttk.Frame(p)
        body.pack(fill="x", pady=(8, 0))
        self.qr_canvas = tk.Canvas(body, width=240, height=240, highlightthickness=0, background="white")
        self.qr_canvas.pack(side="left")
        side = ttk.Frame(body)
        side.pack(side="left", fill="both", expand=True, padx=(12, 0))
        self.cia_label = ttk.Label(side, text="", font=("TkDefaultFont", 10, "bold"))
        self.cia_label.pack(anchor="w")
        ttk.Label(side, wraplength=420, justify="left", text=(
            "Dans FBI : Remote Install > Scan QR Code, puis vise ce code avec la caméra de la console.")).pack(
            anchor="w", pady=(6, 0))
        row = ttk.Frame(side)
        row.pack(anchor="w", fill="x", pady=(8, 0))
        ttk.Label(row, text="Adresse :").pack(side="left")
        self.addr_var = tk.StringVar()
        self.addr_box = ttk.Combobox(row, textvariable=self.addr_var, width=16, state="readonly")
        self.addr_box.pack(side="left", padx=4)
        self.addr_box.bind("<<ComboboxSelected>>", lambda e: self.refresh_install())
        self.url_label = ttk.Label(side, foreground="gray")
        self.url_label.pack(anchor="w")
        ttk.Label(side, wraplength=420, justify="left", text=(
            "Sans caméra : Remote Install > Receive URLs over the network, puis entre l'adresse "
            "IP que la console affiche :")).pack(anchor="w", pady=(10, 0))
        row = ttk.Frame(side)
        row.pack(anchor="w", pady=(4, 0))
        self.console_var = tk.StringVar(value=self.settings.get("console_ip", ""))
        ttk.Entry(row, textvariable=self.console_var, width=16).pack(side="left")
        self.send_button = ttk.Button(row, text="Envoyer à la console", command=self.send_to_console)
        self.send_button.pack(side="left", padx=6)
        self.transfer_label = ttk.Label(side, text="", foreground="#006000")
        self.transfer_label.pack(anchor="w", pady=(8, 0))
        ttk.Label(side, wraplength=420, justify="left", text=(
            "Rapports (version fabriquée en mode debug) : tant que ce mode est ouvert, le jeu lancé sur la "
            "console recopie ici en direct son dossier de diagnostic. Les sessions plus anciennes : A sur "
            "l'écran de fin de partie (L+R+START+SELECT).")).pack(anchor="w", pady=(10, 0))
        self.reports_label = ttk.Label(side, text="", foreground="#006000", wraplength=420, justify="left")
        self.reports_label.pack(anchor="w")
        self.net_note = ttk.Label(p, wraplength=690, justify="left", foreground="gray")
        self.net_note.pack(anchor="w", pady=(8, 0))

    # ---- settings -------------------------------------------------------------------------

    def _load_settings(self) -> dict:
        try:
            return json.loads(SETTINGS.read_text(encoding="utf-8"))
        except (OSError, ValueError):
            return {}

    def _banner_lang(self) -> str:
        return next(k for k, name in BANNER_LANGUAGES.items() if name == self.banner_lang_var.get())

    def _save_settings(self) -> None:
        self.settings["rom"] = self.rom_var.get()
        self.settings["console_ip"] = self.console_var.get()
        self.settings["banner"] = self.banner_var.get()
        self.settings["banner_lang"] = self._banner_lang()
        try:
            SETTINGS.parent.mkdir(parents=True, exist_ok=True)
            SETTINGS.write_text(json.dumps(self.settings, indent=2), encoding="utf-8")
        except OSError:
            pass

    @staticmethod
    def _guess_rom() -> str:
        """A ROM of the game at the root of the repository or in roms/: the European one if there
        is one (the version the project started with), else the first found."""
        found = versions.find_roms([REPO_ROOT, REPO_ROOT / "roms"])
        for code in [versions.DEFAULT_CODE] + sorted(found):
            if found.get(code):
                return str(found[code][0])
        return ""

    # ---- ROM ------------------------------------------------------------------------------

    def choose_rom(self) -> None:
        path = filedialog.askopenfilename(title="Ta copie de Dragon Quest IX",
                                          filetypes=[("ROM Nintendo DS", "*.nds"), ("Tous les fichiers", "*")])
        if path:
            self.rom_var.set(path)

    def rom_version(self) -> versions.Version | None:
        """The version of the chosen ROM, by its header; None if it is not one the project knows."""
        path = self.rom_var.get().strip()
        return versions.rom_version(Path(path)) if path else None

    def shown_version(self) -> versions.Version:
        """The version whose files the panels show: the chosen ROM's, else the European one."""
        return self.rom_version() or versions.all_versions()[versions.DEFAULT_CODE]

    def check_rom(self) -> bool:
        path = self.rom_var.get().strip()
        ok = False
        if not path:
            self.rom_status.configure(text="Choisis le fichier .nds extrait de ta cartouche.", foreground="gray")
        elif problem := _rom_looks_right(path):
            self.rom_status.configure(text=f"Ce fichier ne convient pas : {problem}.", foreground="#c00000")
        else:
            version = self.rom_version()
            self.rom_status.configure(text=f"Dragon Quest IX, {version.label} (l'empreinte exacte est vérifiée "
                                           "à la fabrication).", foreground="#006000")
            ok = True
        if hasattr(self, "sd_status"):   # not yet while the window is being made
            self.refresh_sd_panel()
            self.refresh_install()
        return ok

    # ---- build ----------------------------------------------------------------------------

    def toggle_build(self) -> None:
        if self.proc:
            if messagebox.askyesno("Arrêter", "Arrêter la fabrication en cours ?"):
                self.stop_build()
            return
        if not self.check_rom():
            messagebox.showerror("ROM", f"Choisis d'abord ta ROM de Dragon Quest IX (version {versions.names()}).")
            return
        from .build import BuildError, check_tools
        try:
            check_tools("3ds")
        except BuildError as e:
            messagebox.showerror("Outils manquants", str(e))
            return
        self._save_settings()
        self.log_clear()
        self.progress["value"] = 0
        self.step_label.configure(text="démarrage…")
        self.build_button.configure(text="Arrêter")
        if self.server:
            self.server.paused = True
        cmd = [_python_for_children(), "-u", str(REPO_ROOT / "dqix3ds.py"), "build", self.rom_var.get().strip()]
        if self.debug_var.get():
            cmd.append("--debug")
        cmd += ["--banner", BANNER_CHOICES[self.banner_var.get()], "--banner-lang", self._banner_lang()]
        self.debug_box.configure(state="disabled")
        self.banner_box.configure(state="disabled")
        self.banner_lang_box.configure(state="disabled")
        env = dict(os.environ, PYTHONIOENCODING="utf-8", PYTHONUNBUFFERED="1")
        kwargs = {}
        if os.name == "nt":
            kwargs["creationflags"] = subprocess.CREATE_NO_WINDOW
        else:
            kwargs["start_new_session"] = True
        self.build_start = time.monotonic()
        self.proc = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, cwd=REPO_ROOT,
                                     env=env, **kwargs)
        threading.Thread(target=self._read_build, args=(self.proc,), daemon=True).start()
        self.refresh_install()

    def _read_build(self, proc: subprocess.Popen) -> None:
        for raw in proc.stdout:
            self.events.put(("line", raw.decode("utf-8", errors="replace").rstrip()))
        self.events.put(("exit", proc.wait()))

    def stop_build(self) -> None:
        proc = self.proc
        if not proc:
            return
        if os.name == "nt":   # the compilers are its children: stop the whole tree
            subprocess.run(["taskkill", "/T", "/F", "/PID", str(proc.pid)], capture_output=True,
                           creationflags=subprocess.CREATE_NO_WINDOW)
        else:
            try:
                os.killpg(proc.pid, signal.SIGTERM)
            except OSError:
                pass

    def on_build_line(self, line: str) -> None:
        if line.startswith("== "):
            title = line[3:]
            for name, start in STEPS:
                if title.startswith(name):
                    self.progress["value"] = start
            self.step_label.configure(text=title[:28])
            self.log_add(line, "step")
            return
        m = NINJA_RE.match(line)
        if m:
            done, total = int(m.group(1)), int(m.group(2))
            self.progress["value"] = COMPILE_START + (COMPILE_END - COMPILE_START) * done / max(total, 1)
            self.step_label.configure(text=f"Compilation {done}/{total}")
            if done % 10 and done != total:
                return       # the log keeps one compiler line in ten
        self.log_add(line, "error" if line.startswith("Erreur") or "error:" in line else None)

    def on_build_exit(self, code: int) -> None:
        self.proc = None
        self.build_button.configure(text="Fabriquer")
        self.debug_box.configure(state="normal")
        self.banner_box.configure(state="readonly")
        self.banner_lang_box.configure(state="readonly")
        seconds = time.monotonic() - self.build_start
        took = f"{seconds:.0f} s" if seconds < 90 else f"{seconds / 60:.0f} min"
        if self.server:
            self.server.paused = False
        self.refresh_sd_panel()
        if code == 0:
            self.progress["value"] = 100
            self.step_label.configure(text=f"Prêt ({took})")
        else:
            self.step_label.configure(text="Échec (voir le détail)")
            self.log_add("La fabrication a échoué : le détail est ci-dessus.", "error")
        self.refresh_install()

    # ---- log ------------------------------------------------------------------------------

    def log_clear(self) -> None:
        self.log.configure(state="normal")
        self.log.delete("1.0", "end")
        self.log.configure(state="disabled")

    def log_add(self, text: str, tag: str | None = None) -> None:
        self.log.configure(state="normal")
        self.log.insert("end", text + "\n", tag or ())
        self.log.see("end")
        self.log.configure(state="disabled")

    # ---- install --------------------------------------------------------------------------

    def show_sd_panel(self) -> None:
        """Default mode: say what to copy to the SD card. Stops the Wi-Fi sharing if it was on."""
        if self.server:
            self.server.close()
            self.server = None
        if self.receiver:
            self.receiver.close()
            self.receiver = None
        self.net_panel.pack_forget()
        self.sd_panel.pack(fill="x", padx=8, pady=8)
        self.refresh_sd_panel()

    def show_net_panel(self) -> None:
        """Wi-Fi mode, on the user's request: serves the .cia on the local network."""
        if self.server is None:
            try:
                self.server = netinstall.CiaServer(netinstall.cia_for(self.shown_version()), netinstall.DEFAULT_PORT,
                                                   lambda *e: self.events.put(("net",) + e))
            except OSError as e:
                messagebox.showerror("Wi-Fi", f"Impossible de partager le fichier sur le réseau : {e}")
                return
            self.server.paused = self.proc is not None
        if not self.addresses:
            self.addresses = netinstall.local_addresses()
            self.addr_box.configure(values=self.addresses)
            self.addr_var.set(self.addresses[0])
        if self.receiver is None:
            try:
                self.receiver = reports.ReportReceiver(reports.RECEIVED_DIR, events=lambda *e: self.events.put(
                    ("reports",) + e), addresses=self.addresses)
            except OSError as e:
                self.log_add(f"Réception des rapports impossible : {e}", "error")
            else:
                if self.console_var.get().strip():
                    self.receiver.add_target(self.console_var.get().strip())
        self.transfer_label.configure(text="")
        self.sd_panel.pack_forget()
        self.net_panel.pack(fill="x", padx=8, pady=8)
        self.refresh_install()

    def refresh_sd_panel(self) -> None:
        for (rel, when), (place, label, when_label) in zip(sd_files(self.shown_version()), self.sd_status):
            place.configure(text="/" + rel)
            when_label.configure(text=when)
            path = SD_BUILD / rel
            if path.is_file():
                st = path.stat()
                stamp = time.strftime("%d/%m/%Y %H:%M", time.localtime(st.st_mtime))
                mode = _mode_text(self.shown_version()) if rel.endswith(".cia") else ""
                label.configure(text=f"build/sd/{rel}\n{stamp}, {st.st_size / 2**20:.0f} Mio{mode}", foreground="")
            else:
                label.configure(text=f"build/sd/{rel}\npas encore fabriqué", foreground="gray")

    def open_sd_folder(self) -> None:
        if not SD_BUILD.is_dir():
            messagebox.showinfo("Dossier", "Le dossier build/sd n'existe pas encore : fabrique d'abord l'application.")
            return
        if os.name == "nt":
            os.startfile(SD_BUILD)
        else:
            subprocess.Popen(["open" if sys.platform == "darwin" else "xdg-open", str(SD_BUILD)])

    def refresh_install(self) -> None:
        if self.server is None:
            return
        version = self.shown_version()
        cia = netinstall.cia_for(version)
        self.server.cia_path = cia
        self.net_note.configure(text=(
            f"La console et ce PC doivent être sur le même réseau. La ROM doit déjà être sur la carte SD, dans "
            f"/{version.sd_dir.as_posix()}/dqix.nds : le .cia ne la contient pas. Windows peut demander d'autoriser "
            "Python sur le réseau : accepte pour les réseaux privés."))
        building = self.proc is not None
        ready = self.server is not None and cia.is_file() and not building
        self.qr_canvas.delete("all")
        if ready:
            url = self.server.url(self.addr_var.get())
            self.draw_qr(url)
            self.url_label.configure(text=url)
            stamp = time.strftime("%d/%m/%Y %H:%M", time.localtime(cia.stat().st_mtime))
            self.cia_label.configure(text=f"Application du {stamp} ({cia.stat().st_size / 2**20:.0f} Mio), "
                                          f"version {version.name}{_mode_text(version)}")
            self.send_button.state(["!disabled"])
        else:
            msg = "Fabrication en cours…" if building else "Fabrique d'abord\nl'application"
            self.qr_canvas.create_text(120, 120, text=msg, justify="center", fill="gray")
            self.url_label.configure(text="")
            self.cia_label.configure(text="Pas encore d'application à installer" if not building else
                                     "Fabrication en cours")
            self.send_button.state(["disabled"])

    def draw_qr(self, url: str) -> None:
        matrix = qr_matrix(url)
        n = len(matrix) + 8                       # quiet zone of 4 modules
        scale = max(3, 240 // n)
        size = n * scale
        self.qr_canvas.configure(width=size, height=size)
        self.qr_canvas.create_rectangle(0, 0, size, size, fill="white", outline="")
        for y, row in enumerate(matrix):
            for x, dark in enumerate(row):
                if dark:
                    x0, y0 = (x + 4) * scale, (y + 4) * scale
                    self.qr_canvas.create_rectangle(x0, y0, x0 + scale, y0 + scale, fill="black", outline="")

    def send_to_console(self) -> None:
        ip = self.console_var.get().strip()
        if not ip or not self.server:
            messagebox.showinfo("Console", "Entre l'adresse IP que FBI affiche dans « Receive URLs over the network ».")
            return
        if self.receiver:
            self.receiver.add_target(ip)
        self._save_settings()
        url = self.server.url(self.addr_var.get())
        self.transfer_label.configure(text=f"Envoi de l'adresse à {ip}…", foreground="#006000")

        def work():
            try:
                netinstall.send_to_fbi(ip, url)
                self.events.put(("sent", ip, None))
            except OSError as e:
                self.events.put(("sent", ip, str(e)))
        threading.Thread(target=work, daemon=True).start()

    def on_net(self, kind: str, client: str, *rest) -> None:
        if self.receiver:   # the console's address: the PC announces itself to it straight
            self.receiver.add_target(client)
        if kind == "start":
            self.transfer_label.configure(text=f"La console {client} télécharge l'application…", foreground="#006000")
        elif kind == "progress":
            sent, size = rest
            self.transfer_label.configure(text=f"La console {client} télécharge : {sent / 2**20:.0f} / "
                                               f"{size / 2**20:.0f} Mio", foreground="#006000")
        elif kind == "done":
            self.transfer_label.configure(text=f"Envoyée à {client} : FBI l'installe. Relance ensuite le jeu "
                                               "depuis le menu HOME.", foreground="#006000")
        elif kind == "error":
            self.transfer_label.configure(text=f"Envoi à {client} interrompu : {rest[0]}", foreground="#c00000")

    # ---- loop -----------------------------------------------------------------------------

    def poll(self) -> None:
        try:
            while True:
                ev = self.events.get_nowait()
                if ev[0] == "line":
                    self.on_build_line(ev[1])
                elif ev[0] == "exit":
                    self.on_build_exit(ev[1])
                elif ev[0] == "net":
                    self.on_net(*ev[1:])
                elif ev[0] == "reports":
                    kind, client, info = ev[1:]
                    if kind == "received":
                        text = reports.describe(info)
                        self.reports_label.configure(text=text, foreground="#006000")
                        self.log_add(text)
                    elif kind == "live":
                        text = f"Console {client} reliée en direct : session {info}"
                        self.reports_label.configure(text=text + f"\n(copie dans build/rapports/{info})",
                                                     foreground="#006000")
                        self.log_add(text)
                    elif kind == "live-file":
                        self.log_add(f"Capture reçue : {info}")
                    elif kind == "live-end":
                        self.reports_label.configure(text=f"Console {client} déconnectée (session {info})",
                                                     foreground="gray")
                        self.log_add(f"Console {client} déconnectée")
                    elif kind == "pilot":
                        self.log_add(f"Pilotage de {client} : {info}")
                    else:
                        self.reports_label.configure(text=f"Réception des rapports de {client} interrompue : {info}",
                                                     foreground="#c00000")
                elif ev[0] == "sent":
                    ip, err = ev[1], ev[2]
                    if not err:
                        self.transfer_label.configure(text=f"La console {ip} a reçu l'adresse.", foreground="#006000")
                    else:
                        self.transfer_label.configure(text=f"La console {ip} ne répond pas ({err}). FBI attend-il dans "
                                                           "« Receive URLs over the network » ?", foreground="#c00000")
        except queue.Empty:
            pass
        self.root.after(100, self.poll)

    def on_close(self) -> None:
        if self.proc:
            if not messagebox.askyesno("Quitter", "Une fabrication est en cours. L'arrêter et quitter ?"):
                return
            self.stop_build()
        self._save_settings()
        if self.server:
            self.server.close()
        if self.receiver:
            self.receiver.close()
        self.root.destroy()


def main() -> int:
    if os.name == "nt":
        try:   # sharp text on high-DPI screens
            import ctypes
            ctypes.windll.shcore.SetProcessDpiAwareness(1)
        except (AttributeError, OSError):
            pass
    root = tk.Tk()
    App(root)
    root.mainloop()
    return 0


def cmd_gui(args) -> int:
    return main()
