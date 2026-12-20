# dqix3ds

Dragon Quest IX en application 3DS native : le code du jeu DS est traduit pour le processeur
de la 3DS au lieu de tourner dans le mode DS de la console. Pensé pour la console elle-même,
tous modèles : 3DS, 3DS XL, 2DS, New 3DS, New 3DS XL, New 2DS XL.

Versions du jeu prises en charge, chacune reconnue à son empreinte :

| Version | Code | SHA-1 de la ROM | Dossier sur la carte SD | Application |
|---|---|---|---|---|
| européenne (anglais, français, allemand, espagnol, italien) | YDQP | `ff761d349709f329c8ac4bd0023fdce21861e8a1` | `/3ds/dqix3ds/` | `cias/dqix3ds.cia` |
| américaine (anglais, français, espagnol) | YDQE | `c7c3014c237900c8281289b8bc76a781969b6278` | `/3ds/dqix3ds-usa/` | `cias/dqix3ds-usa.cia` |
| japonaise | YDQJ | `4b219246c06343ad56cedfb183ea3bd737776eda` | `/3ds/dqix3ds-jpn/` | `cias/dqix3ds-jpn.cia` |

L'application fabriquée depuis une version ne lit que la ROM de cette version. Chaque version a
son dossier sur la carte (ROM, sauvegarde, diagnostics) et son propre titre sur le menu HOME :
elles peuvent être installées côte à côte sans partager de sauvegarde. Plus bas,
`/3ds/dqix3ds/` et `dqix3ds.cia` désignent ceux de la version européenne ; remplace-les par ceux
de ta version.

Projet libre ([licence MIT](LICENSE)) et non officiel : il n'a aucun lien avec Square Enix,
Level-5 ni Nintendo, et ne contient ni ne distribue rien du jeu. Voir « Licence et
avertissement » en bas de cette page.

## Ce que contient le dépôt, ce que tu apportes

Ce dépôt se partage librement : il ne contient que des outils, le code du runtime et des
faits sur le jeu (empreinte de la ROM, adresses, noms de fonctions issus de
[dqix-decomp](https://github.com/DQIX/dqix-decomp), dans le domaine public). Pas un octet du
jeu, et rien de Nintendo : ni BIOS, ni firmware, ni clés.

Tu apportes ce qui ne se partage pas :
- **ta copie du jeu**, extraite de ta cartouche (fichier `.nds`) ;
- si tu veux, **ta sauvegarde** au format `.sav` brut (linker, nds-bootstrap, émulateur DS).

L'outil fabrique tout le reste sur ta machine, à partir de ta ROM : le code traduit,
l'icône et les titres (tirés de la bannière du jeu), l'image du menu HOME (le haut de l'écran
titre, logo compris, dans la langue de ta console), l'application 3DS. Ce qu'il produit
contient le jeu : c'est pour ta console, ne le partage pas.

## État

Les deux moteurs 2D de la DS sont dessinés (rendu logiciel), sur PC et sur la console : logos,
générique d'ouverture, écran titre, menus et création du personnage s'affichent et répondent
aux boutons ; la vidéo d'ouverture se lit. La 3D est dessinée depuis le 20/12/2026
(personnages, décors, combats : moteur géométrique de la DS ; sur la console, polygones
dessinés par la puce graphique de la 3DS, rendu logiciel en secours et sur PC). Sur New 3DS,
la 2D est dessinée sur le troisième cœur pendant que le jeu continue. **Pas encore de son.** Sur la
console, la vitesse s'affiche au-dessus de l'image ; toucher l'écran du bas hors de l'image DS
montre le journal (et le cache). Voir
[docs/ROADMAP.md](docs/ROADMAP.md) pour les étapes et
[docs/ARCHITECTURE.md](docs/ARCHITECTURE.md) pour la conception.

## Fabriquer l'application

### Outils

- Python 3.11 ou plus récent ;
- CMake et Ninja ;
- devkitPro avec devkitARM et libctru (paquet `3ds-dev`, voir
  [devkitpro.org](https://devkitpro.org/wiki/Getting_Started)).

Sous Windows, l'installateur de devkitPro fournit MSYS2 : CMake et Ninja s'y ajoutent avec
`pacman -S mingw-w64-ucrt-x86_64-cmake mingw-w64-ucrt-x86_64-ninja` (shell UCRT64). L'outil
les trouve aussi là sans réglage.

Le jeu s'installe sur le menu HOME (un `.cia`) : il faut aussi
[makerom](https://github.com/3DSGuy/Project_CTR/releases) et
[bannertool](https://github.com/carstene1ns/3ds-bannertool/releases), à mettre dans le PATH
ou dans `tools/bin` de devkitPro (`C:\devkitPro\msys2\opt\devkitpro\tools\bin` sous Windows).

### La fenêtre

```
python dqix3ds.py gui
```

(ou double-clic sur `dqix3ds_gui.pyw`). Tu choisis ta ROM, tu cliques sur « Fabriquer », et la
fenêtre indique quels fichiers copier sur la carte SD, et où. Par défaut elle n'ouvre aucun
port et n'utilise pas le réseau. Le bouton « Installer par le Wi-Fi (QR code)… » passe, si tu
le veux, à l'installation sans retirer la carte (voir « Sur la console » plus bas) ; « Arrêter
le partage » revient à la copie sur la carte. Elle marche sous Windows, macOS et Linux avec le
Tkinter livré avec Python (sous Linux : paquet `python3-tk` si besoin).

### Une commande

```
python dqix3ds.py build chemin/vers/ta-rom.nds
```

Elle reconnaît la version de ta ROM et vérifie son empreinte, extrait le code, le traduit en C,
compile pour la 3DS (deux minutes environ, davantage la première fois) et prépare `build/sd/`, à
copier à la racine de la carte SD. Pour la version européenne :

```
cias/dqix3ds.cia           l'application, à installer sur le menu HOME
3ds/dqix3ds/dqix.nds       ta ROM : le jeu y lit ses données (option --no-rom pour ne pas la copier)
```

(`cias/dqix3ds-usa.cia` et `3ds/dqix3ds-usa/dqix.nds` pour l'américaine, `-jpn` pour la
japonaise.) Chaque version se fabrique dans son propre dossier (`build/` pour l'européenne,
`build/usa/` et `build/jpn/` pour les autres) : en fabriquer une ne défait pas les autres.

Quand le jeu est sélectionné sur le menu HOME, l'écran du haut montre le logo sur le ciel de
l'écran titre (dans la langue de la console pour les versions européenne et américaine) ; `--banner soir` ou `--banner nuit` prend le coucher de soleil ou la nuit
(le jeu choisit selon l'heure de la console) au lieu du jour.

### Sur la console

Il faut une console avec Luma3DS et FBI. Le jeu se lance depuis le menu HOME, comme un
autre jeu : installe `cias/dqix3ds.cia` avec FBI (SD > cias > dqix3ds.cia > Install CIA).
Après chaque nouvelle fabrication, réinstalle-le de la même façon. Le `.cia` peut ensuite être
effacé de la carte ; la ROM doit rester dans `/3ds/dqix3ds/`.

**Installer par le Wi-Fi, sans toucher à la carte SD.** La ROM doit y être une fois pour
toutes (`/3ds/dqix3ds/dqix.nds`) ; ensuite, chaque nouvelle version s'installe depuis le PC.
Dans la fenêtre, le bouton « Installer par le Wi-Fi (QR code)… » (ou `python dqix3ds.py serve`)
sert le `.cia` sur ton réseau local, tant que ce mode est ouvert, et affiche un QR code ; dans
FBI : Remote Install > Scan QR Code. C'est le `.cia` de la version de la ROM choisie dans la
fenêtre ; `serve` sert le dernier fabriqué, ou celui de `--jeu usa` (`eur`, `jpn`). Sans caméra : Remote Install > Receive
URLs over the network, puis « Envoyer à la console » dans la fenêtre avec l'adresse que FBI
affiche (ou `python dqix3ds.py serve --send <IP de la console>`). La console et le PC doivent
être sur le même réseau. Le fichier va de ton PC à ta console et nulle part ailleurs : ne
mets pas le `.cia` en ligne, il contient le jeu.

Dans `/3ds/dqix3ds/` s'écrit la sauvegarde (`dqix.sav`, au format `.sav` brut : tu peux y
mettre la tienne). Langue et nom du joueur sont ceux de la console (la version japonaise est en
japonais quelle que soit la langue). L+R+START+SELECT quitte.

### Signaler un problème

Chaque lancement crée un dossier de diagnostic, `/3ds/dqix3ds/diag/<date>_<heure>/` (les 10
derniers sont gardés). On y trouve :

| Fichier | Contenu |
|---|---|
| `rapport.txt` | ce que le jeu a utilisé et qui manque encore (3D, son, vidéo...), scène par scène, avec la vitesse de chaque scène ; réécrit toutes les 10 secondes |
| `vitesse.csv` | la vitesse seconde par seconde (images par seconde, charge, temps par partie) |
| `journal.log` | le journal du runtime |
| `touches.txt`, `session.txt`, `sauvegarde_debut.sav` | tout ce qu'il faut pour rejouer la partie à l'identique sur PC : boutons et stylet image par image, horloge, langue et nom de la console, sauvegarde au départ |
| `capture_NN_<image>.png` / `.bin` | les captures : les deux écrans, et l'état de la mémoire vidéo |

Quand quelque chose a l'air faux (image cassée, lenteur, blocage), **touche l'écran du bas à
droite de l'image DS** : une capture est enregistrée (« Capture 1 enregistrée » s'affiche) et
notée dans le rapport, à l'image près. Sur PC, `python dqix3ds.py replay <dossier>` rejoue la
session : mêmes touches aux mêmes images, depuis la même sauvegarde, donc les mêmes écrans ; il
dit si les deux parties sont restées identiques (empreintes de la mémoire toutes les 10 secondes).

**Sans sortir la carte SD** : ouvre sur le PC le mode Wi-Fi (fenêtre > « Installer par le
Wi-Fi », ou `python dqix3ds.py serve`), sur le même réseau que la console. Tant qu'il est ouvert,
le jeu lancé sur la console recopie son dossier de diagnostic sur le PC **en direct**, dans
`build/rapports/<date>_<heure>/` : journal, vitesse, touches au fil de la partie, rapport toutes
les 10 secondes, captures dès qu'elles sont prises. Le jeu n'attend jamais le réseau ; si la
liaison se coupe (veille, PC fermé), il la reprend tout seul. Les sessions plus anciennes
s'envoient depuis l'écran de fin (L+R+START+SELECT, ou après une erreur) : **A : envoyer les
rapports au PC**. Sans ce mode ouvert sur le PC, la console ne fait qu'écouter : rien ne sort.
Windows peut demander d'autoriser Python sur le réseau : accepte pour les réseaux privés.

**Piloter la console depuis le PC** (pour tester une version sans être devant) : tant que la
console est reliée en direct, `python dqix3ds.py console touches "A:5 _:30 DOWN:4"` appuie sur
des touches (touche:images ; `_` aucune ; `T128,96` touche l'écran du bas), `console capture`
prend une capture, `console relancer` redémarre le jeu, `console installer` y installe la
dernière version fabriquée (`build/3ds/dqix3ds.cia`) puis le relance, `console etat` montre où
on en est ; `--attendre 30` suit le journal de la console. Chaque commande est signée avec une
clé créée au premier build 3DS (`build/pilotage.key`, jamais versionnée) et intégrée au `.cia` :
la console n'obéit qu'au PC qui a fabriqué son application. Dès qu'une touche vient du PC, la
partie s'enregistre dans `dqix_pilote.sav` et plus dans ta `dqix.sav`, jusqu'au prochain
lancement.

Ce dossier contient ta sauvegarde et le nom de ta console : ne le donne qu'à qui tu veux.

## Développement

```
python dqix3ds.py info    <rom.nds>          # en-tête de la ROM
python dqix3ds.py extract <rom.nds>          # code décompressé dans build/extract/ (build/usa/extract/...)
python dqix3ds.py analyze [--jeu usa]        # analyse de flot, rapport dans build/analysis/
python dqix3ds.py recomp [--jeu usa]         # C généré dans build/gen/ (build/usa/gen/...)
python dqix3ds.py disasm [--jeu jpn] main:020C3B74  # désassemble des fonctions (nom ou adresse)
python dqix3ds.py check-decoder [--jeu usa]  # compare le décodeur avec objdump (devkitARM)
python dqix3ds.py build <rom.nds> --target pc  # version PC (gcc), pour mettre au point plus vite
python dqix3ds.py serve [--send IP]          # sert le dernier .cia sur le réseau local (QR code pour FBI)
                                             # et reçoit les rapports de la console dans build/rapports/
python dqix3ds.py replay <dossier de session> [--images 900,1200] [--fenetre]  # rejoue une session sur PC
python -m unittest discover -s tools/tests
```

`--jeu` choisit la version (`eur` par défaut, `usa`, `jpn`), une fois sa ROM extraite.
`import-functions` régénère les listes des fonctions (`config/functions/eur.tsv`, `usa.tsv`,
`jpn.tsv`) depuis un clone de dqix-decomp. Les adresses propres à chaque version (fonctions
remplacées, adresses lues par le runtime) sont dans `config/game.toml` ; `replay` prend la ROM et
la version PC de la version de la session.

La version PC se lance avec `build/pc/dqix3ds <rom.nds>` (`build/usa/pc/`, `build/jpn/pc/` pour
les autres versions) : une fenêtre (SDL3) montre les deux
écrans. Options : `-v` (détails dans le journal), `-vv` (tout), `--scale N` (taille de la
fenêtre), `--headless` (sans fenêtre ni attente, pour les essais), `--save fichier.sav` (par
défaut : le `.sav` à côté de la ROM), `--lang N` (langue du firmware, 2 = français par défaut),
`--name NOM` (nom du joueur). Le journal s'affiche et s'écrit dans `dqix3ds.log` (dossier
courant), la session de diagnostic dans `diag/` (dossier courant).

| Touche | Bouton DS |
|---|---|
| flèches | croix directionnelle |
| X, Z, S, A | A, B, X, Y |
| Q, W | L, R |
| Entrée, Retour arrière (ou Maj droite) | START, SELECT |
| souris (clic gauche) sur l'écran du bas | stylet |
| Tab (maintenue) | avance rapide |
| F12, Échap | capture dans le dossier de la session, quitter |

Variables d'environnement pour les essais :

| Variable | Effet |
|---|---|
| `DQIX_MAX_FRAMES=600` | s'arrête après ce nombre d'images |
| `DQIX_KEYS="900:START,905:,975:A+B,980:,990:TOUCH@128/96"` | appuie sur des boutons ou sur l'écran tactile à partir de ces images (liste vide : relâche) ; `DQIX_KEYS=@touches.txt` les lit dans un fichier |
| `DQIX_RTC="2026-12-20 14:03:22"` | heure de l'horloge DS au démarrage (ensuite, elle suit le temps du jeu) |
| `DQIX_DIAG=0` | pas de dossier de session |
| `DQIX_SHOTS=600,1200` | capture les deux écrans à ces images (`shot_000600.png`) et note l'état des moteurs 2D dans le journal |
| `DQIX_DUMP_VRAM=1` | avec `DQIX_SHOTS` : écrit aussi la VRAM, les palettes, l'OAM et les registres (`vram_000600.bin`) |
| `DQIX_WATCH_IO=04001000-04001010` | note dans le journal chaque écriture du jeu dans ces registres |
| `DQIX_SELFTEST=interp` | compare l'interpréteur au code recompilé sur des fonctions du jeu, puis s'arrête |
| `DQIX_PROFILE=profil.bin` | relève 4 000 fois par seconde où en est le programme ; `python tools/profile.py dqix3ds.exe profil.bin --frames 1700-3400` liste les fonctions où passe le temps (Windows) |

## Organisation

| Dossier | Contenu |
|---|---|
| `tools/dqix3ds/` | Outils en Python : lecture de la ROM, analyse, recompilateur, fabrication de l'application |
| `runtime/` | Bibliothèque C qui remplace le matériel DS, pour la 3DS et le PC |
| `cmake/` | Chaîne de compilation 3DS (devkitARM, libctru) |
| `config/` | Empreintes des ROM, listes des fonctions et adresses de chaque version, réglages propres au jeu |
| `build/` | Tout ce qui est produit depuis ta ROM, jamais versionné (`build/usa/`, `build/jpn/` : les autres versions) |
| `roms/` | Tes ROMs et sauvegardes, jamais versionnées |

## Soutenir le projet

dqix3ds est gratuit et le restera. Si tu veux aider à couvrir les coûts de développement, tu
peux soutenir le projet sur Ko-fi : [ko-fi.com/dhmetha](https://ko-fi.com/dhmetha). Un don ne
donne accès à rien de plus : tout est déjà dans ce dépôt, pour tout le monde.

## Licence et avertissement

Le code de ce dépôt est sous licence **MIT** (fichier [LICENSE](LICENSE)) : chacun peut
l'utiliser, le copier, le modifier, le redistribuer ou le vendre, pour n'importe quel usage, à
une seule condition : garder la mention de copyright, qui nomme dqix3ds et son adresse, et le
texte de la licence dans toute copie du code, entière ou partielle. La liste des fonctions
(`config/functions/`) vient de dqix-decomp, dans le domaine public.

Le logiciel est fourni **tel quel, sans aucune garantie**. Son auteur n'est responsable
d'aucun dommage lié à son usage : perte de sauvegarde, problème sur la console ou sur
l'ordinateur, ou autre. Installer une application non officielle sur une 3DS (Luma3DS, FBI)
se fait à tes risques.

La licence ne couvre que le code de ce dépôt. Dragon Quest IX, ses données et ce que l'outil
fabrique à partir de ta ROM (application, code traduit, images) appartiennent à leurs ayants
droit : utilise ta propre copie du jeu, obtenue légalement, et ne partage pas ce qui en est
tiré. Dragon Quest, Square Enix, Level-5, Nintendo DS et Nintendo 3DS sont des marques de leurs
propriétaires respectifs ; elles ne sont citées que pour dire avec quoi ce projet fonctionne.
