# Architecture

## Le principe

Un jeu DS est un programme pour deux processeurs ARM : un ARM9 à 67 MHz qui fait tourner
le jeu, et un ARM7 à 33 MHz qui gère le son, l'écran tactile et le Wi-Fi. Le jeu pilote
directement le matériel DS (affichage 2D et 3D, son, transferts mémoire) : il n'y a pas de
système d'exploitation entre les deux.

dqix3ds découpe le travail en deux parties :

1. **Le recompilateur** (Python, sur PC) lit la ROM, retrouve chaque fonction du jeu et
   la traduit en C. On compile ce C pour la 3DS : le code du jeu tourne directement sur
   le processeur ARM11, à 804 MHz sur New 3DS, au lieu de 67 MHz.
2. **Le runtime** (C) remplace le matériel DS : mémoire, interruptions, minuteurs,
   transferts, cartouche et sauvegarde, affichage 2D et 3D sur la puce graphique de la 3DS
   (PICA200), et son.

La cible est la console elle-même : chaque étape se valide sur une vraie 3DS. Le même
runtime se compile aussi pour PC, où l'on développe et débogue plus vite ; un émulateur 3DS
n'est pas une cible.

Le partage entre plateformes est net : `boot.c` et le reste du runtime sont communs ;
`main_3ds.c` et `coro_ctr.c` (3DS), `main_pc.c` et `coro_win32.c` (PC) font le lien avec la
machine (`platform.h` : commandes, rythme des images, journal, sortie).

## Ce que le dépôt contient, ce que l'utilisateur apporte

Le dépôt est partageable : il ne contient que des outils, du code écrit pour le projet et des
faits sur le jeu (empreinte SHA-1 de la ROM, adresses, noms de fonctions repris de
dqix-decomp, dans le domaine public). Aucun octet du jeu, et rien de Nintendo : ni BIOS, ni
firmware, ni clés. Le runtime refait lui-même ce que le BIOS et le firmware DS font.

L'utilisateur apporte ce qui ne peut pas se partager : sa copie du jeu (et, s'il le veut,
sa sauvegarde). `python dqix3ds.py build` fait tout le reste sur sa machine : extraction,
traduction en C, icône et titres tirés de la bannière de la ROM, compilation, dossier prêt
pour la carte SD. Ce qui en sort contient le jeu : c'est pour sa console, pas pour être
partagé.

```
ROM .nds ──extract──▶ code décompressé ──analyse──▶ fonctions ──recomp──▶ C généré
                                                                             │
                     config/ (correctifs, réglages) ────────────────────────┤
                                                                             ▼
                                         runtime (3DS ou PC) ──compilation──▶ .cia / .exe
```

## Ce qu'on sait de Dragon Quest IX (YDQP)

Les chiffres ci-dessous sont ceux de la version européenne. Les versions américaine (YDQE) et
japonaise (YDQJ) ont le même découpage (35 overlays dans les mêmes zones), mais leur code est à
d'autres adresses : quelques octets plus bas pour l'américaine, davantage pour la japonaise,
dont les overlays se chargent aussi ailleurs. D'où une liste de fonctions et des adresses par
version (`config/functions/`, `config/game.toml`).

Relevé par `python dqix3ds.py extract` :

- ARM9 : 972 Kio fixes à 0x02000000, plus 6 Kio copiés en ITCM au démarrage. NitroSDK 4.2.
- 35 overlays (2,1 Mio) : des morceaux de code que le jeu charge à la demande. Ils se
  répartissent en 6 zones mémoire distinctes, avec un seul overlay chargé par zone à la fois.
- ARM7 : 164 Kio, le composant son et système standard de Nintendo.
- Bibliothèques embarquées : Mobiclip (vidéos des cinématiques), Wi-Fi local, Nintendo Wi-Fi
  Connection (service fermé depuis 2014, à neutraliser).
- 7 516 fichiers de données.

Relevé par `python dqix3ds.py analyze` :

- 14 809 fonctions, soit 726 528 instructions exécutables. Le jeu est presque entièrement
  en code ARM : 184 fonctions seulement sont en Thumb, presque toutes dans l'overlay 31.
- 441 tables de sauts (les `switch` du C d'origine), toutes reconnues.
- 1 115 appels indirects (méthodes virtuelles, pointeurs de fonction), résolus à l'exécution.
- 654 appels visent une zone partagée par plusieurs overlays : la cible dépend de l'overlay
  chargé à ce moment-là.
- L'overlay 29 contient le code anti-copie, chiffré dans la ROM et déchiffré par le jeu au
  démarrage. Il ne peut pas être recompilé à l'avance : l'interpréteur du runtime l'exécute.

## Sources externes

- **[dqix-decomp](https://github.com/DQIX/dqix-decomp)** (domaine public) : ses configurations
  européenne, américaine et japonaise ciblent exactement nos ROM. On en importe les listes des
  fonctions (`config/functions/`, via `import-functions`), que notre analyse complète.
- **DQ9Recompiled** (MIT) et **dqix-enhanced** (GPL-3.0) : recompilations de DQIX pour PC
  et Android. Elles prouvent que le code du jeu se recompile, et leurs correctifs (mode
  60 fps) servent de référence pour comprendre le jeu. Leur code n'est pas repris
  (voir « Licence »).

Ce qui n'existe pas encore, et c'est le gros du travail, c'est un runtime pour la 3DS.

## Choix de conception

**Traduction en C, une fonction C par fonction du jeu.** Les registres du processeur DS
sont des variables locales, que le compilateur place dans les registres de l'ARM11. Les
appels directs deviennent des appels C. Les sauts indirects (pointeurs de fonction, tables
de sauts) passent par une table de correspondance « adresse DS → fonction C ». Un
interpréteur de secours exécute le code qu'on n'aurait pas trouvé à l'avance.

**Overlays.** Chaque overlay est recompilé à part. Le runtime sait quel overlay occupe
chaque zone, et c'est la table de correspondance qui choisit la bonne fonction.

**Mémoire.** Une table de pages de 16 Kio fait correspondre les adresses DS à la mémoire de
la 3DS : RAM principale et ses miroirs, ITCM, DTCM, WRAM. Une lecture ou une écriture en RAM
coûte quelques instructions. Les adresses du matériel (registres, VRAM) passent par des
fonctions dédiées. Quand le recompilateur peut prouver qu'un accès vise la RAM, il génère
un accès direct.

**Threads.** Le petit système de threads du SDK Nintendo est remplacé par des coroutines,
chaque thread du jeu ayant sa propre pile. Le code qui change de thread est remplacé par un
appel au runtime : c'est le seul endroit où l'exécution sort du modèle « appel/retour C ».

**Temps et interruptions.** Le jeu se cale sur le rafraîchissement de l'écran (VBlank). Le
runtime exécute le jeu jusqu'à ce qu'il attende le VBlank, puis traite l'image : interruptions,
rendu, son. Le matériel répond instantanément (transferts, calculs 3D), si bien que les
boucles qui attendent une fin d'opération sortent tout de suite. Une boucle qui attend un
autre thread du jeu sans dormir (le chargeur en arrière-plan) est traitée comme l'instruction
Halt : un tour qui ne change rien laisse le temps aller jusqu'à la prochaine interruption.

**Affichage.**
- 2D : un rendu logiciel ligne par ligne, simple et exact (`gpu2d.c`). Sur New 3DS, le jeu
  copie les registres de chaque ligne à son HBlank et un thread du troisième cœur dessine ;
  le jeu attend la dernière ligne à la VBlank, avant de toucher la mémoire vidéo.
- 3D : les commandes 3D du jeu (matrices, sommets, textures) sont traitées par le runtime
  (`gpu3d.c`, en virgule fixe comme la DS : ce que le jeu relit est exact) ; la liste de
  polygones de l'image est dessinée par le PICA200 (`pica3d.c`), ou en logiciel
  (`render3d.c`) sur PC et en secours. Les textures DS, qui utilisent des palettes que le
  PICA200 ne gère pas, sont converties et gardées en cache.
- Effets DS : contours (edge marking) et brouillard sont appliqués après coup sur l'image
  relue, avec la profondeur et le stencil ; ombrage toon, transparence et polygones
  d'ombre suivent la DS.

**Son.** L'ARM7 est recompilé comme l'ARM9. Ses 16 voies de son sont mixées par le runtime
puis jouées par le DSP de la 3DS. Le tout tourne sur un cœur séparé du jeu.

**Cartouche et sauvegarde.** Les lectures de cartouche lisent les données sur la carte SD :
plus de temps de chargement de cartouche. La sauvegarde garde le format DS : on peut
reprendre son fichier `.sav` actuel (nds-bootstrap, flashcard) et l'y renvoyer.

## Les consoles visées

| | Old 3DS / 2DS | New 3DS / New 3DS XL / New 2DS XL |
|---|---|---|
| Processeur | 268 MHz, 2 cœurs | 804 MHz, 4 cœurs, cache L2 |
| Mémoire pour le jeu | ~64 Mio | ~124 Mio (178 Mio en mode étendu) |
| Écrans | 400×240 et 320×240 | identiques |
| Objectif | au mieux, à évaluer une fois la perf mesurée | 30 fps stables, puis options |

Les modèles XL ont les mêmes écrans en plus grand : rien à adapter. La seule différence qui
compte est la puissance des New 3DS. Une seule application pour tous : elle demande les
804 MHz et le cache L2 quand ils existent, et affiche sa vitesse pour qu'on mesure chaque
modèle. Sur Old 3DS, le code traduit (33 Mio) tient dans la mémoire disponible ; la vitesse
dira jusqu'où on peut aller.

## Ce qui viendra par-dessus

Une fois le jeu fidèle à l'original :
- écran du haut en 400×240 (caméra 3D élargie, interface replacée) ;
- 60 fps en option : la vitesse du jeu dépend du nombre d'images, donc il faut modifier la
  logique du jeu, comme l'a fait DQ9Recompiled ;
- choix du rendu : pixels nets 1:1 ou agrandi ;
- éventuellement la 3D stéréoscopique.

## Licence

MIT (fichier `LICENSE` à la racine) : libre pour tout usage, à condition de garder la
mention de copyright (qui nomme dqix3ds et son adresse) et la licence dans les copies, avec
l'exclusion de garantie et de responsabilité.

Conséquence pour le développement : aucun code sous licence GPL ne doit entrer dans le dépôt
(melonDS, dqix-enhanced...), car il imposerait la GPL à l'ensemble. Ces projets et GBATEK
servent à comprendre le comportement du matériel et du jeu ; le code est écrit ici. Du code
sous licence MIT (DQ9Recompiled) ne peut être repris qu'avec sa notice de copyright, à garder
à côté. Les bibliothèques liées (libctru, citro3d, SDL3) sont sous licence zlib, compatible.
