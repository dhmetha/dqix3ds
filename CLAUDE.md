# Consignes pour les agents

Le projet est décrit dans README.md, docs/ARCHITECTURE.md et docs/ROADMAP.md. Ce fichier fixe
ce qui peut en sortir : **tout ce qui est commité ou poussé est public et définitif** (forks,
caches, archives), même effacé ensuite. Dans le doute, on ne publie pas et on demande.

## Ce qui ne se publie jamais

Ni dans les fichiers, ni dans les messages de commit, noms de branche, tags, issues, PR ou releases :

1. **Rien du jeu ni de Nintendo** : ROM, sauvegarde, données extraites, code généré, images,
   sons ou textes du jeu, captures d'écran, BIOS, firmware, clés. Tout cela reste dans `build/`
   (ignoré). Pas de `git add -f`. Pas de release avec un `.cia` ou un `.3dsx` : ils contiennent
   le jeu.
2. **Rien de personnel** : vrai nom, employeur, adresse e-mail autre que l'identité git du dépôt,
   chemins de dossier personnel, nom de la console, réseau Wi-Fi, adresses IP ou MAC réelles,
   numéros de série, codes ami, contenu des rapports de diagnostic. Le dépôt est publié sous un
   pseudonyme : rien ne doit le relier à une personne.
3. **Aucune aide au piratage** : pas de site de ROM ni de « où trouver le jeu ». Le seul discours
   est « ta propre copie, extraite de ta cartouche ».
4. **Protection anti-copie** : décrire le runtime comme une reproduction fidèle de la console
   (il fournit ce qu'une vraie console fournit : adresse MAC du firmware, réglages). Ne jamais
   dire que la protection est contournée, cassée, désactivée ou patchée ; pas de mode d'emploi
   pour la déjouer, rien qui serve hors de ce projet (linkers, émulateurs).
5. **Marques** : Dragon Quest, Square Enix, Level-5 et Nintendo ne sont cités que pour dire avec
   quoi le projet fonctionne. Pas de logo ni d'illustration officielle, rien qui suggère un lien
   officiel.
6. **Argent** : aucun don, sponsor, lien de paiement ou publicité sans décision explicite de
   l'utilisateur dans la session. C'est ce qui aggrave le plus le risque juridique.
7. **Code d'autrui** : pas de code repris de projets à licence incompatible (dqix-enhanced est
   en GPL-3.0). Les sources utilisées sont citées dans docs/ARCHITECTURE.md.
8. **Ton** : factuel et neutre. Pas d'avis sur la légalité (« c'est légal », « ils ne peuvent
   rien faire »), pas de propos sur les ayants droit.

## Commit et push

- Committer et pousser seulement sur demande explicite de l'utilisateur, dans la session même.
  Une autorisation passée ne vaut pas pour la suite. Pas de force push ni de réécriture
  d'historique publié sans demande explicite.
- Avant un commit : relire `git diff --cached` en entier au regard des règles ci-dessus et lancer
  `python tools/publish_guard.py check`.
- Les hooks git de `tools/githooks` bloquent ce qui se détecte mécaniquement (fichiers du jeu,
  binaires, termes personnels, chemins personnels, e-mails, adresses MAC, sites de ROM). Sur un
  nouveau clone : `git config core.hooksPath tools/githooks`. Les termes personnels sont dans
  `.git/info/publish-denylist`, hors du dépôt : ne jamais les recopier ailleurs.
- Un hook qui bloque : s'arrêter, montrer le blocage à l'utilisateur. Jamais `--no-verify`,
  jamais modifier ou désactiver les hooks, le script ou la denylist pour passer.
- `git push` demande toujours confirmation (`.claude/settings.json`). Avant, résumer ce qui part :
  commits, fichiers, et tout point douteux.
