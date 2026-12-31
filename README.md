# openFences

> **Organisez votre bureau Windows en zones.** Une alternative open source à
> [Stardock Fences](https://www.stardock.com/products/fences/) : regroupez
> raccourcis, fichiers et dossiers dans des panneaux translucides posés sur le
> bureau.

![plateforme](https://img.shields.io/badge/plateforme-Windows%2010%2F11-blue)
![langage](https://img.shields.io/badge/langage-C%2B%2B20-%23f34b7d)
![portable](https://img.shields.io/badge/portable-sans%20installation-green)
![licence](https://img.shields.io/badge/licence-MIT-yellow)

---

![Aperçu d'openFences](docs/apercu.png)

---

## Présentation

openFences s'insère dans le bureau de Windows et y affiche des **zones**
(Fences) semi-transparentes à l'effet verre dépoli. On y glisse les icônes du
bureau, les fichiers de l'Explorateur ou les éléments d'une autre zone : ils y
restent regroupés, rangés et toujours accessibles.

Écrit en C++ natif (Win32 + Direct2D), c'est un **seul exécutable portable** :
aucune installation, aucune dépendance, aucune bibliothèque runtime à
installer. La configuration vit à côté de l'exe, dans `config.json`.

Les zones sont des fenêtres enfants de l'arbre du bureau : elles **restent
visibles avec `Win+D`** et ne perturbent pas le comportement normal du bureau.

---

## Fonctionnalités principales

### 🗂 Organisation

- **Zones sur le bureau** : créez autant de zones que vous voulez, déplacez-les,
  redimensionnez-les, repliez-les ou renommez-les.
- **Glisser-déposer** depuis le bureau, l'Explorateur ou une autre zone
  (fichiers, dossiers, raccourcis et éléments shell comme « Ce PC »). Vers une
  zone normale, les fichiers restent à leur emplacement ; vers une zone associée
  à un dossier, ils y sont déplacés sans écraser les homonymes. En cas de drop
  partiel, seules les références réellement acceptées quittent la zone source.
- **Association d'un dossier** : une zone peut afficher le contenu d'un dossier
  et le **surveiller en direct** (tout changement y est répercuté).
- **Tri** par nom, date de modification, type ou taille, avec **tri automatique
  par nom** en option.
- **Recherche instantanée** dans les zones associées à un dossier.
- **Affichage en grille ou en liste**, au choix par zone.
- **Hauteur automatique** : la zone adapte sa hauteur à son contenu.

### 🎨 Mise en page et apparence

- **Grille d'alignement magnétique** au déplacement *et* au redimensionnement,
  avec trois tailles de grille (fine, moyenne, grande) ou désactivation : les
  zones s'alignent proprement en lignes et en colonnes.
- **Verre dépoli** : flou du fond du bureau, teinte et bordure réglables.
- **Thème global** sombre, clair ou automatique (suit le réglage clair/sombre
  de Windows) : appliqué à toutes les zones d'un coup depuis le menu du tray,
  et suivi en direct en mode automatique.
- **Panneau d'apparence** par zone : couleurs de fond et de barre de titre
  (palettes prédéfinies ou personnalisées), opacité, police et taille,
  alignement du titre, hauteur de la barre de titre, mode d'affichage
  (grille ou liste), tri automatique par nom et hauteur automatique.
- **Menu contextuel de zone** : renommer, nouvelle zone, sous-menu
  « Nouveau » hérité du bureau (ou du dossier associé), supprimer la zone,
  trier par (nom, date, taille, type), associer ou dissocier un dossier.
  Sur un élément : menu shell habituel, « Retirer de la zone » (les fichiers
  restent intacts) ou « Supprimer » (corbeille, avec confirmation et avertissement
  si Windows ne peut pas recycler le fichier). La suppression ne cible que les
  icônes visibles actuellement présentes dans la zone.
- **Menus contextuels Fluent** dessinés maison, à l'aspect Windows 11.

### ⌨️ Utilisation

- **Multi-sélection** : `Ctrl+clic`, `Maj+clic` (plage), rectangle à la souris
  ou `Ctrl+A`. Une seule zone affiche une sélection à la fois.
- **Presse-papiers interne** : `Ctrl+C`, `Ctrl+X`, `Ctrl+V` entre zones.
- **Navigation clavier** : flèches, `Maj+flèches`, `Début`/`Fin`,
  `Page préc.`/`Page suiv.`, `Entrée` pour ouvrir, `F2` pour renommer
  (l'élément sélectionné, ou le titre de la zone si rien n'est sélectionné ou
  après un clic sur la barre de titre), `Suppr` pour retirer, `Échap` pour
  désélectionner.
- **Annuler / rétablir** : `Ctrl+Z` et `Ctrl+Y` pour les éditions d'icônes
  (retrait, collage, renommage, déplacement). Les raccourcis sont suspendus
  pendant un geste ; une vraie opération sur des fichiers invalide l'historique
  au lieu de laisser croire qu'elle peut être annulée par un instantané.
- **Renommage explicite** : un simple clic sur une entrée déjà sélectionnée ne
  déclenche plus le renommage ; utilisez `F2` ou le menu contextuel. Un
  double-clic ouvre l'élément sans passer en renommage. Pendant le renommage
  du titre d'une zone, un double-clic sur le titre sélectionne tout le texte
  sans effacer le brouillon ; `Ctrl+A` fait de même et la frappe suivante
  remplace la sélection. Un simple clic positionne le curseur à l'endroit cliqué ;
  l'insertion, Retour arrière, Suppr, les flèches, Début et Fin fonctionnent à
  cet index. Cliquer dans la zone en cours de renommage ne la fait pas quitter
  ni ne déclenche son passage au premier plan.
  Pendant le renommage d’une entrée, cliquez pour placer le curseur ou
  glissez pour sélectionner du texte. `Ctrl+A/C/X/V` agit sur le texte du nom ;
  hors renommage, `Ctrl+C/X/V` conserve son rôle entre zones.
- **Source introuvable** : si une entrée d’une zone normale ne peut plus être
  ouverte parce que sa source a disparu, **Localiser…** permet de choisir
  un nouveau raccourci ou un programme sans changer le nom ni la position.
- **Raccourci global** `Ctrl+Maj+H` : masquer/afficher les icônes du bureau.

### 🔄 Bureau et premier plan

- **Clic gauche dans une zone** : toutes les zones passent au premier plan,
  comme avec le clic sur l'icône du tray, et la zone cliquée reçoit le focus.
- **Clic gauche sur l'icône du tray** : bascule les zones entre le bureau et
  le premier plan. Un second clic les renvoie sur le bureau.
- **Montée transitoire** : par défaut, les zones soulevées restent de simples
  fenêtres — dès qu'une autre fenêtre est activée, elle repasse devant,
  comme avec n'importe quelle fenêtre.
- **Option « Garder au premier plan »** : cochée dans le menu du tray, elle
  maintient les zones au-dessus de toutes les fenêtres ; un clic gauche les
  ramène alors devant au lieu de les renvoyer sur le bureau.
- **Retour sur le bureau** : les zones sont reconstruites par le même chemin
  qu'au démarrage, ce qui garantit un affichage correct.
- **Double-clic neutralisé** : un double-clic sur l'icône ne compte que pour
  une seule bascule. L'infobulle indique l'état courant et l'action du
  prochain clic.

### 🔒 Confidentialité et réseau

- **Aucune communication réseau** : openFences n'ouvre aucune connexion et
  n'embarque ni télémétrie ni mise à jour automatique.
- **Pare-feu Windows** : à chaque lancement, l'application vérifie la présence
  de deux règles de blocage qui lui sont propres — `openFences - bloquer entrant`
  et `openFences - bloquer sortant` (tous profils, tout protocole, groupées sous
  `openFences`) — et les crée ou les met à jour si elles manquent ou ne ciblent
  plus l'exécutable courant. Sans droits administrateur, la création demande une
  fois l'élévation (UAC) ; les lancements suivants se contentent de vérifier.

### 🖥 Menu de la zone de notification

- **Clic gauche** : basculer bureau ↔ premier plan
- **Clic droit** :
  - Nouvelle zone
  - Masquer / afficher toutes les zones
  - Garder au premier plan
  - Masquer / afficher les icônes du bureau
  - Démarrer avec Windows
  - Grille d'alignement : désactivée, petite (10 px), moyenne (20 px) ou
    grande (40 px)
  - Thème : sombre, clair ou automatique (suit Windows)
  - Opacité globale : fixe la même opacité, de 20 à 100 %, dans le panneau
    d’apparence de toutes les zones. Le menu indique si leurs valeurs diffèrent.
  - À propos d'openFences : version, lien du dépôt GitHub
  - Quitter

---

## Démarrage rapide

1. Récupérez `openfences.exe` depuis la
   [page des releases](https://github.com/cedricpetite/openFences/releases)
   (ou compilez-le depuis les sources, voir ci-dessous).
2. Placez-le où vous voulez et lancez-le : l'icône apparaît dans la zone de
   notification.
3. Glissez des icônes dans une zone du bureau, ou créez-en une via le menu de
   la zone / du tray.
4. Clic droit sur l'icône du tray → **« Démarrer avec Windows »** si vous le
   souhaitez.

> **Astuce** : si les icônes du bureau sont masquées, les zones se mettent en
> attente. Rétablissez-les avec le menu du tray ou `Ctrl+Maj+H`.

---

## Configuration

Portable : la configuration est enregistrée dans **`config.json`**, à côté de
`openfences.exe`. Elle contient la disposition des zones, leur apparence, leurs
icônes, l'éventuel dossier associé et les préférences globales (thème
d'apparence, grille d'alignement, état de masquage).

Avant chaque écriture, la dernière version valide est conservée dans
**`config.json.bak`** (copie atomique) ; un fichier déjà corrompu ne remplace
jamais cette sauvegarde. Si `config.json` devient illisible au démarrage et
qu'une sauvegarde valide existe, l'application propose de la restaurer
(bouton « Non » par défaut). Le fichier illisible est de toute façon conservé
sous **`config.json.bad`** (ou **`config.json.bad.1`**, etc., si ce nom existe) ;
en cas de refus ou sans sauvegarde valide,
l'application repart d'une configuration par défaut plutôt que de refuser de
démarrer.

---

## Compilation

Prérequis : Windows 10/11, Visual Studio 2017 ou plus récent (outils C++ MSVC),
CMake 3.20+.

```bash
cmake -S cpp -B cpp/build -G "Visual Studio 17 2022" -A x64
cmake --build cpp/build --config Release --target openfences
```

Produit : `cpp/build/Release/openfences.exe` (CRT statique `/MT`, aucune
dépendance externe).

---

## Structure du projet

```
openFences/
├── cpp/
│   ├── CMakeLists.txt
│   ├── app.ico
│   └── src/
│       ├── main.cpp            # entrée, tray, gestion du bureau
│       ├── fence_window.cpp    # fenêtre de zone (drag, resize, menus, sélection)
│       ├── render.cpp          # rendu Direct2D (verre dépoli, icônes, texte)
│       ├── context_menu.cpp    # menus Fluent façon Windows 11
│       ├── settings_panel.cpp  # panneau de réglages d'apparence
│       ├── config.cpp          # lecture/écriture JSON, démarrage auto
│       ├── firewall.cpp        # règles de blocage du pare-feu Windows
│       ├── explorer_sort.cpp   # comparaison de tri des éléments shell
│       ├── icon_extract.cpp    # extraction des icônes shell
│       └── menu_icons.cpp      # glyphes vectoriels des menus
├── docs/
│   └── apercu.png              # capture d'écran du README
├── CHANGELOG.md                # historique des versions
├── LICENSE                     # licence MIT
└── README.md
```

---

## Technique

- **Langage** : C++20
- **Windows** : Win32 natif, fenêtres enfants `WS_CHILD | WS_EX_LAYERED` +
  `UpdateLayeredWindow`, OLE drag-and-drop
- **Rendu** : Direct2D, DirectWrite, WIC
- **JSON** : [nlohmann/json](https://github.com/nlohmann/json) (header-only)
- **Build** : CMake + MSVC, x64, CRT statique

---

## Licence

MIT

Voir le [change-log](CHANGELOG.md) pour l'historique des versions.

---

## Remerciements

- [Stardock Fences](https://www.stardock.com/products/fences/), dont l'idée
  originale a inspiré ce projet.
- [nlohmann/json](https://github.com/nlohmann/json) pour la sérialisation.
- La conception Fluent de Microsoft, pour l'inspiration visuelle des menus.
