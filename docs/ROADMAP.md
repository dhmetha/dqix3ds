# Feuille de route : Dragon Quest IX sur 3DS

Chaque phase se termine par un résultat qu'on peut vérifier. Si une phase bloque, on le
voit avant d'avoir investi dans les suivantes.

La cible est la console : 3DS, 3DS XL, 2DS, New 3DS, New 3DS XL, New 2DS XL. Depuis la
phase 2, chaque étape produit aussi l'application 3DS, pour mesurer la vitesse sur chaque
modèle au fur et à mesure (un émulateur ne la mesure pas).

## Phase 1 : extraction et analyse

- [x] Lecture de la ROM : en-tête, tables d'overlays, système de fichiers
- [x] Décompression de l'ARM9 et des overlays (vérifiée sur les 35 overlays)
- [x] Vérification de la ROM par SHA-1 (`config/game.toml`)
- [x] Trois versions du jeu (20/12/2026) : européenne (YDQP), américaine (YDQE), japonaise
      (YDQJ), reconnues au code de l'en-tête puis vérifiées par SHA-1. Chacune a sa liste de
      fonctions (`config/functions/`, de dqix-decomp), ses adresses dans `config/game.toml`
      (fonctions remplacées, adresses du runtime, écrites dans `build/gen/version.c`), son
      dossier de fabrication (`build/`, `build/usa/`, `build/jpn/`), son dossier sur la carte SD
      et son titre sur le menu HOME. Vérifié sur PC : les versions américaine et japonaise
      vont jusqu'à la scène d'introduction après la création du personnage. Piège réglé pour la
      japonaise : le premier contrôle anti-copie (`021D9B60`) était pris pour une fonction de
      l'overlay 30 à la même adresse ; les entrées des trois contrôles sont maintenant déclarées
      dans l'overlay 29 pour chaque version
- [x] Décodeur d'instructions ARM et Thumb (ARMv5TE), identique à objdump de devkitARM sur
      les 726 528 instructions exécutables du jeu (`check-decoder`)
- [x] Liste des fonctions importée de dqix-decomp (`config/functions/eur.tsv`) et complétée par
      l'analyse : 14 809 fonctions, dont 33 ajoutées
- [x] Analyse de flot : code et données séparés, 441 tables de sauts, aucune cible inconnue
- [x] Overlay 29 (anti-copie chiffré) identifié : laissé à l'interpréteur

**Résultat :** `python dqix3ds.py analyze` produit `build/analysis/report.txt`.

Reste pour plus tard : l'ARM7 (son, écran tactile), analysé quand on le recompilera en phase 3.

## Phase 2 : recompilateur et runtime minimal (PC)

- [x] Génération de C pour chaque fonction (`recomp`) : 14 809 fonctions, 727 594 instructions,
      81 fichiers ; 3 instructions laissées au runtime, toutes dans des fonctions remplacées
- [x] Runtime : état du processeur, table de pages, table « adresse → fonction » (overlays
      reconnus à leur contenu), interpréteur ARM/Thumb de secours
- [x] Interpréteur vérifié contre le code recompilé (`DQIX_SELFTEST=interp` : 3 651 cas, dont la
      décompression complète de l'ARM9, 8 millions d'instructions)
- [x] Le code de démarrage du jeu s'exécute jusqu'à sa boucle principale : décompression de
      l'ARM9, contrôles anti-copie de l'overlay 29 (interprété), threads, lecture de la
      sauvegarde, overlays de l'introduction, puis la boucle d'images de l'overlay 17

**Résultat :** le jeu démarre sur PC, sans image, avec un journal de ce qu'il fait (threads,
overlays chargés, sauvegarde, échanges avec l'ARM7, boucles où passe le temps).

Données de la console (réglé le 19/12/2026) : au démarrage, le jeu lit des données que le
firmware d'une vraie console place en mémoire, dont son adresse MAC (`OS_GetMacAddress`,
6 octets en `027FFCF4`). Sans elles, il finit par tourner indéfiniment sur l'écran de
chargement qui suit la création du personnage. Le démarrage (`runtime/src/boot.c`) les fournit
comme le firmware, avec une adresse au préfixe Nintendo.

À suivre :
- le décodeur vidéo Mobiclip (overlay 16, assembleur écrit à la main) saute d'un bloc à
  l'autre par des sauts calculés qui ne reviennent pas : seule son entrée `02195F78` est
  recompilée (`extra_functions` dans `config/game.toml`), le reste passe par l'interpréteur.
  Pour le recompiler, il faudra le traiter comme une seule fonction dont les sauts calculés
  deviennent un `switch` sur leurs cibles connues.

Réglé en phase 4 : le jeu ne réagissait pas aux boutons parce que l'ARM7 simulé écrivait X, Y
et le bouton debug dans la disposition du registre matériel ; le jeu les voyait enfoncés en
permanence et refermait l'écran titre.

## Phase 3 : système

- [x] Threads du SDK en coroutines, interruptions, VBlank, minuteurs, transferts mémoire
- [x] Cartouche : lectures de la ROM, sauvegarde compatible `.sav`
- [ ] ARM7 recompilé, communication entre les deux processeurs. Pour l'instant, un ARM7 simulé
      (`runtime/src/arm7.c`) répond à la synchronisation de démarrage, aux requêtes de
      sauvegarde, à l'écran tactile, à l'horloge (date et heure de la console) et aux listes
      de commandes du son (sans jouer de son)

**Résultat attendu :** le jeu tourne sur PC, enchaîne ses images et lit ses fichiers.

## Phase 4 : affichage sur PC

- [x] Moteurs 2D en rendu logiciel, ligne par ligne (`runtime/src/gpu2d.c`) : fonds texte,
      affines, bitmap et étendus, palettes étendues, sprites (affines, bitmap, fenêtre),
      fenêtres, transparence, luminosité. Manquent la mosaïque et la capture d'écran
- [x] Fenêtre SDL3 sur PC, captures PNG et état des moteurs pour les essais
- [x] Commandes et écran tactile (clavier, souris)
- [x] Interruption du FIFO géométrique (le jeu attendait la fin de ses envois 3D)
- [x] Moteur 3D (20/12/2026) : moteur géométrique de la DS en virgule fixe, exact
      (`runtime/src/gpu3d.c` : matrices et piles, éclairage, coordonnées de texture,
      triangles, quadrilatères et bandes, faces cachées, découpage, tests de boîte, de position
      et de vecteur, GXSTAT et RAM_COUNT), et rendu logiciel (`runtime/src/render3d.c` :
      tampon Z ou W, couleurs et textures corrigées en perspective, les sept formats de
      texture, modulation, décalque, toon et surbrillance, test et mélange alpha, ombres,
      contours, brouillard ; textures décodées en cache). La couche 3D est mélangée à la 2D avec
      son alpha. Vérifié sur PC avec une session de la console rejouée : village, cinématiques,
      combat. Sur PC, 1,3 ms par image 3D pour 1 800 polygones (environ 150 000 pixels
      remplis) ; une division tous les 16 pixels, le reste en virgule fixe, pour l'ARM11
- [ ] 3D : anticrénelage, polygones en fil de fer, fond 3D tiré d'une image, lignes (comptés
      dans le rapport quand le jeu s'en sert)

**Résultat :** logos, générique d'ouverture, écran titre, menus et création du personnage
s'affichent et répondent aux boutons (image 2000 environ). Depuis le 20/12/2026, la 3D aussi. Depuis le
19/12/2026, la création du personnage est suivie de son chargement, puis de la première scène
(texte « Hé ho ! Il y a quelqu'un, là-haut ? ») : le jeu attendait l'horloge de l'ARM7, puis
ne trouvait pas les données de la console décrites en phase 2.

**Résultat attendu :** le jeu jouable sur PC, 3D comprise.

La vidéo d'ouverture (Mobiclip, overlay 16) se lit déjà, en VRAM affichée directement ; sur PC,
80 % de son temps passe dans l'interpréteur (voir la piste de la phase 2).

## Phase 5 : la 3DS

- [x] Compilation avec devkitARM (`cmake/3ds.cmake`, sans dépendre du CMake de MSYS2) :
      `.3dsx` de 33 Mio, icône et titres tirés de la bannière de la ROM
- [x] `python dqix3ds.py build <rom>` : de la ROM au dossier pour la carte SD, en une commande
- [x] Premier lancement sur console (New 3DS, installé en `.cia`) : même déroulé que sur PC
      jusqu'à l'overlay 4, 59,8 images/s, 9,5 % d'une image utilisés dans la boucle de
      l'overlay 17 (sans rendu ni son, donc pas encore représentatif)
- [ ] Même mesure sur Old 3DS
- [x] Les deux écrans DS sur la console (rendu 2D logiciel copié dans les framebuffers),
      vitesse au-dessus, journal en touchant l'écran du bas hors de l'image
- [x] 3D sur la console : la liste de polygones de chaque image est dessinée sur le troisième
      cœur de la New 3DS pendant que le jeu continue (une image de décalage, invisible) ; sur
      Old 3DS, à la VBlank. Le temps de dessin de chaque image 3D est mesuré (`vitesse.csv`,
      rapport : « dessin 3D »)
- [x] 3D sur la PICA200 (20/12/2026, `runtime/src/pica3d.c`, citro3d) : les polygones de la
      liste DS, déjà transformés et découpés par `gpu3d.c`, sont envoyés tels quels (shader de
      passage `runtime/shaders/gx.v.pica`) ; textures décodées en cache (RGBA5551, RGBA8 pour
      A3I5/A5I3), tampon Z ou W, test et mélange alpha, translucides triés comme la DS. L'image,
      la profondeur et le stencil (ID de polygone, brouillard) sont relus pour que contours,
      brouillard et mélange avec la 2D restent ceux de `render3d.c`. Un test au démarrage
      vérifie le sens des lignes, des textures et du stencil ; s'il échoue, rendu logiciel.
      Test réussi sur New 3DS le 20/12/2026 : toutes les images 3D passent par la puce
- [x] 2D sur le troisième cœur de la New 3DS (20/12/2026) : à chaque HBlank, le jeu ne fait que
      copier les registres de la ligne ; un thread dessine les lignes et convertit les images
      pour les écrans ; à la VBlank, le jeu attend la dernière ligne. Sur PC et Old 3DS, le
      dessin reste immédiat (images identiques au pixel près)
- [ ] Son via le DSP, sur un cœur séparé
- [ ] Commandes, écran tactile, mise en veille, bouton HOME

**Résultat attendu :** l'écran titre sur la console (New 3DS d'abord, Old 3DS mesurée).

## Phase 6 : jouable

- [ ] Profilage et optimisation : 30 fps stables sur New 3DS. Mesuré par l'utilisateur sur
      New 3DS : 10 à 15 images/s pendant la création du personnage. Sur PC, 91 % du temps y
      passait dans le rendu 2D. Depuis le 19/12/2026 :
      - le rendu 2D travaille par tuile (une ligne de tuile lue d'un coup) ;
      - les couches sont peintes de l'arrière vers l'avant, au lieu d'être parcourues à chaque
        pixel ;
      - un pixel n'est mélangé à la couche du dessous que si une transparence le demande.
      Résultat : 3,7 fois plus rapide sur PC pendant la création du personnage, à l'image près
      (43 captures comparées). Sur 3DS :
      - copie vers les écrans par bandes de 16 colonnes, sans table de couleurs ;
      - en retard, une image sur deux au plus n'est pas dessinée ;
      - une ligne d'état détaille le temps par image (2D, affichage, charge de la DS).
      Mesuré sur New 3DS le 20/12/2026 (3D en logiciel) : 33,9 ms par image dans les champs
      (jeu 25, 2D 6,6, affichage 2,2), soit la moitié de la vitesse ; 17,9 ms en combat.
      Depuis :
      - 3D sur la puce graphique, 2D sur le troisième cœur (phase 5) ;
      - le thread du chargeur en arrière-plan du jeu (`BackgroundLoaderThreadFunction`)
        interrogeait son état environ 2 000 fois par image en attendant le thread principal :
        un appel qui ne change rien laisse maintenant le temps aller jusqu'à la prochaine
        interruption, comme l'instruction Halt (`hook_BackgroundLoaderThread`, threads.c).
        Sur PC, 60 % de temps en moins dans le code du jeu, images identiques ;
      - un appel direct ne sauvegarde et ne recharge plus que les registres que la fonction
        appelée (et celles qu'elle appelle directement) peut toucher (`_call_registers`,
        recomp.py) : code 7 % plus petit, mémoire identique au bit près sur deux sessions
        rejouées ;
      - le rapport donne le temps par thread du jeu, et sur New 3DS un profileur par
        échantillonnage (`runtime/src/sampler_3ds.c`, troisième cœur) liste les fonctions du
        jeu où va le temps (option CMake `DQIX3DS_PROFILE_FUNCTIONS`), et à quoi sert le
        troisième cœur ;
      - la ROM est lue sur la carte SD par morceaux de 64 Kio gardés en mémoire (`cart.c`) : le
        jeu la demande par blocs de 512 octets, et chaque lecture de la carte coûtait un appel au
        système (548 lectures au lieu de plus de 19 000 sur une session) ;
      - après la puce graphique, contours, brouillard et conversion de l'image se font en une
        seule passe (`finish_gpu`, render3d.c), vérifiée identique au pixel près sur PC ;
      - les copies DMA de mémoire à mémoire se font par pages entières.
      Mesuré sur New 3DS le 20/12/2026 avec la puce graphique : 20 à 25 ms par image dans les
      champs et en combat. Le cœur du jeu attend la 2D un tiers du temps : il calcule l'image
      puis attend que le troisième cœur la dessine. Piste suivante : dessiner chaque image
      pendant que le jeu calcule la suivante. Profileur PC : `DQIX_PROFILE=<fichier>`, puis
      `tools/profile.py`
- [x] `.cia` avec icône et titre tirés de ta ROM (bannière : le haut de l'écran titre, logo dans
      les 5 langues du jeu), installé et lancé sur New 3DS ; depuis le 19/12/2026, c'est la
      seule forme de l'application (plus de `.3dsx`), makerom et bannertool sont obligatoires
- [x] Fenêtre (Tkinter) : ROM, fabrication, puis les fichiers à copier sur la carte SD ; sur
      demande seulement, installation par le Wi-Fi avec FBI (QR code ou envoi direct de
      l'adresse), le PC servant le `.cia` sur le réseau local tant que ce mode est ouvert
- [ ] Import et export de ta sauvegarde actuelle : le format `.sav` brut est déjà celui du
      runtime (`/3ds/dqix3ds/dqix.sav`) ; reste à le vérifier avec une vraie sauvegarde
- [ ] Réglages pour Old 3DS selon les mesures, si c'est jouable

**Résultat attendu :** DQIX installé comme un jeu 3DS, joué du début à la fin.

## Phase 7 : améliorations

- [ ] Écran du haut en 400×240
- [ ] Mode 60 fps
- [ ] Options d'affichage (pixels nets, agrandi)
- [ ] 3D stéréoscopique (à évaluer)

## Diagnostics

Chaque lancement, sur PC comme sur la console, écrit un dossier de session
(`diag/<date>_<heure>/`, `runtime/src/diag.c`) : rapport des fonctions du matériel que le jeu
utilise et qui manquent, scène par scène (une scène = les overlays en mémoire), vitesse par
scène et seconde par seconde, captures à la demande (écran du bas, à droite de l'image ; F12
sur PC), et l'enregistrement des entrées. Le déroulé ne dépend que de la sauvegarde de départ,
de l'horloge de départ (l'horloge DS suit ensuite le temps du jeu) et des entrées :
`python dqix3ds.py replay <session>` rejoue sur PC une session de la console, image pour image,
et compare les empreintes de la mémoire (vérifié identique d'une exécution à l'autre sur PC ;
reste à le vérifier entre la console et le PC).

Sur la console, la session se recopie en direct sur le PC par le Wi-Fi tant que le PC est en
mode Wi-Fi (`runtime/src/net_3ds.c` ↔ `tools/dqix3ds/reports.py`, dans `build/rapports/`) : le
PC s'annonce en UDP (port 8644), la console s'y connecte en TCP et envoie le dossier puis chaque
ajout, à la VBlank, sans jamais bloquer le jeu. Validé sur New 3DS le 20/12/2026.

Par la même liaison, le PC peut piloter la console (`python dqix3ds.py console ...`,
`tools/dqix3ds/pilot.py`) : touches, captures, relance, installation d'une nouvelle version
(AM, puis relance de l'application). Commandes signées en HMAC-SHA256 avec une clé propre au
PC qui fabrique (`build/pilotage.key`, intégrée au `.cia`), un nonce par liaison et un compteur ;
la partie s'enregistre alors à part (`dqix_pilote.sav`). Testé côté PC avec une fausse console
(`tools/tests/test_pilot.py`). Validé sur New 3DS le 20/12/2026 (installation et relance d'une
nouvelle version, touches, captures).

## Outils

| Outil | Pour | État |
|---|---|---|
| Python 3.11+ | les outils `dqix3ds` | installé |
| gcc, CMake, Ninja, SDL3 (MSYS2 ucrt64 de devkitPro, `C:\devkitPro\msys2\ucrt64`) | runtime PC | installé |
| devkitARM r68, libctru 2.7.1, citro3d 1.7.1 (`C:\devkitPro\msys2\opt\devkitpro`) | build 3DS | installé |
| makerom 0.19.0, bannertool 1.2.3 (`tools/bin` de devkitPro) | fabriquer le `.cia` | installé |
| Une 3DS avec Luma3DS et FBI | installer le `.cia` | dès maintenant |
