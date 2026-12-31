# Change-log d'openFences

Toutes les modifications notables de l'application sont consignées dans ce
fichier. Le format s'inspire de [Keep a Changelog](https://keepachangelog.com/fr/1.1.0/) ;
le numéro de version affiché est celui de `cpp/src/version.h`.

## [Non publié]

### Ajouté

- **Opacité globale** : le menu de notification fixe la même opacité dans
  les paramètres d’apparence de toutes les zones, de 20 à 100 %.
- **Source introuvable** : une entrée d’une zone normale peut être reliée à
  un autre raccourci ou programme en gardant son libellé et sa position.

### Corrigé

- **Renommage des entrées** : placement du curseur à la souris en grille et
  en liste, sélection du texte et raccourcis du presse-papiers Windows.
- **Reconstruction des zones** : la hauteur dépliée est préservée, les anciens
  HWND recyclés ne détruisent plus les nouvelles zones et un échec de création
  conserve l’état précédent au lieu d’insérer une zone invalide.
- **Préservation de la configuration** : un `.bad` existant n’est jamais écrasé ;
  si la copie de secours échoue, l’application s’arrête sans remplacer le fichier
  original. Les polices trop longues, dimensions excessives, couleurs malformées
  et fichiers dont la taille dépasse 64 MiB sont mieux validés.
- **Watcher et rendu** : les handles du watcher ont un propriétaire explicite et
  son redémarrage attend la fin du thread. Un `Resize` échoué est retenté au lieu
  de laisser une zone sans surface.
- **Panneau de réglages** : `WM_DESTROY` termine la boucle modale et permet de
  rouvrir le panneau normalement.
- **Pare-feu** : les restrictions d’adresses, ports, interfaces, services,
  packages, utilisateurs et IPsec sont validées et effacées. Les règles
  existantes sont modifiées sur place et les nouvelles sont configurées après un
  ajout initialement désactivé.

## [1.0.0] — 2026-12-20

### Ajouté

- **Licence MIT** : le fichier `LICENSE` annoncé par le README est maintenant
  présent à la racine du dépôt.

### Corrigé

- **Activation d’un second ou troisième écran** : `WM_DISPLAYCHANGE` n’est plus
  confondu avec `WM_SETTINGCHANGE`. Sa valeur `lParam`, qui contient la largeur
  et la hauteur de l’écran, n’est plus lue comme un pointeur de chaîne, ce qui
  pouvait provoquer un plantage ou une fermeture lors d’un changement d’écran
  ou de résolution.
- **Sous-menus au bord des écrans** : le pointeur peut désormais traverser les
  ombres entre un menu et son sous-menu sans fermer ce dernier. Le routage
  privilégie le flyout, les clics dans les ombres restent dans le menu et une
  temporisation de 400 ms laisse le temps de rejoindre la cible. Un clic
  réellement extérieur continue de tout fermer.
- **Dissociation d’un dossier** : la barre de recherche disparaît immédiatement
  et les icônes sont replacées depuis le nouveau bord du contenu, sans conserver
  l’ancien décalage de 28 px.
- **Fermeture de session Windows** : les modifications encore en attente dans le
  temporisateur de sauvegarde sont écrites sur `WM_ENDSESSION`, même si Windows
  termine le processus sans détruire la fenêtre propriétaire.
- **Configuration endommagée** : une racine JSON sans tableau `fences` est enfin
  reconnue comme corrompue, ce qui active la conservation en `.bad` et la
  restauration proposée de `.bak` au lieu d’écraser la sauvegarde avec une
  configuration vide. Les entrées malformées au sein d’un tableau valide sont
  préservées telles quelles lors de la sauvegarde suivante.
- **Redémarrage d’Explorer** : les suppressions de zone et reconstructions
  différées sont annulées lors d’une reconstruction, pour qu’un ancien HWND
  recyclé ne puisse pas cibler une autre zone.
- **Recherche, libellés et rendu** : le curseur de recherche est recalculé après
  effacement ou changement de police et reste visible pour un texte long ; le
  fond du libellé sélectionné suit les renommages et les changements de taille.
  Les index de filtre et carets sont bornés, la copie WIC vers DIB respecte le
  contrat GDI et les échecs de présentation ne sont plus ignorés.
- **Gestes souris** : une perte de capture interrompt aussi le défilement d’une
  zone ou d’une liste de polices au lieu de le laisser actif sans bouton.

## [0.12.0] — 2026-12-19

### Ajouté

- **Sauvegarde de `config.json`** : avant chaque écriture, la dernière version
  valide est copiée vers `config.json.bak` (remplacement atomique) ; un
  fichier déjà corrompu n'écrase jamais cette sauvegarde. Au démarrage, si
  `config.json` est illisible, il est conservé sous `config.json.bad` et
  l'application propose de restaurer `config.json.bak` (bouton « Non » par
  défaut : repartir d'une configuration par défaut, sauvegarde intacte).
- **Sélection du titre en renommage** : un double-clic sur la barre de titre
  sélectionne tout le texte sans réinitialiser le brouillon en cours. `Ctrl+A`
  est également pris en charge : la frappe remplace la sélection et Retour
  arrière l'efface. La surbrillance suit la largeur et l'alignement réels du titre.
  Un simple clic positionne désormais le curseur à l'index le plus proche grâce
  à DirectWrite, avec insertion, suppression et navigation clavier à cet index.
  Cliquer dans la zone en cours de renommage ne l'annule plus et ne déclenche
  plus son détachement au premier plan.
- **Premier plan au clic dans une zone** : un clic gauche détache toutes les
  zones du bureau comme le fait le tray, place la zone cliquée au-dessus des
  autres fenêtres et lui donne le focus. Le clic du tray les ramène sur le bureau.

### Modifié

- **Renommage d'une entrée** : un simple clic sur une entrée déjà sélectionnée
  ne déclenche plus le renommage, même après une pause ; il faut passer par
  `F2` ou le menu contextuel. Un double-clic ouvre l'application sans laisser
  la boîte de renommage ouverte.

### Corrigé

- **Suppression et glisser-déposer sécurisés** : seuls les éléments visibles et
  actuellement présents dans la zone peuvent être supprimés, et uniquement dans
  le dossier associé pour une zone mappée. Un avertissement apparaît si Windows
  ne peut pas passer par la corbeille. Les zones normales répondent `COPY` pour
  ne pas faire supprimer les originaux par l'Explorateur ; les drops partiels ne
  retirent que les chemins acceptés et l'historique est invalidé après toute
  opération fichier réelle.
- **Sélection et gestes** : les plages Maj excluent les résultats masqués, les
  chemins sont comparés sans tenir compte de la casse et les commandes
  éditoriales sont bloquées pendant un drag. Les changements de dossier survenus
  pendant un geste sont appliqués à sa fin, et un rebuild Explorer est différé
  pendant les menus, confirmations et opérations OLE.

## [0.11.0] — 2026-12-18

### Ajouté

- **Thème global** : « Thème » dans le menu du tray propose Sombre, Clair ou
  Automatique (suit le réglage clair/sombre de Windows). Le choix s'applique
  à toutes les zones d'un coup ; en mode automatique, un changement de thème
  Windows est suivi en direct (`WM_SETTINGCHANGE`). La palette claire inverse
  texte, voile, bordure, séparateur, surbrillance, chevron et boîte de
  recherche ; le panneau de renommage et la barre de recherche s'adaptent au
  thème. `config.json` gagne les clés `theme` et `appliedTheme` (défauts :
  sombre) et sauvegarde désormais toute la palette par zone
  (`borderColor`, `sepColor`, `textColor`, `iconTextColor`, `accentColor`),
  les fichiers existants restant compatibles. Au démarrage, les couleurs
  ne sont réappliquées que si le thème effectif a changé : des réglages
  manuels par zone survivent au redémarrage.

### Corrigé

- **`F2` sur le titre d'une zone** : le raccourci ne faisait rien sans
  sélection d'icône. Il renomme maintenant la zone (même comportement que le
  double-clic sur le titre) ; un clic sur la barre de titre cible aussi le
  renommage de la zone même si une icône restait sélectionnée, tandis que la
  navigation clavier ou un clic sur une icône redonne `F2` au renommage de
  l'élément.

## [0.10.0] — 2026-12-17

### Ajouté

- **Pare-feu Windows** : deux règles de blocage `openFences - bloquer entrant`
  et `openFences - bloquer sortant` (tous profils, tout protocole, groupe
  `openFences`) ciblant l'exécutable courant. Vérifiées à chaque lancement et
  recréées ou mises à jour si absentes, désactivées ou obsolètes ; création
  élevée via le mode `--firewall-rules` (UAC) sur une session non
  administrateur (`1f0bb51`).

### Documentation

- **Capture d'écran** `docs/apercu.png` (`4ac2777`) affichée sous les badges du
  README et reprise dans les descriptions des releases.
- **Documents de développement** : retrait des fichiers obsolètes
  (`CLAUDE.md`, `CPP_DESIGN.md`, `DEV_PLAN.md`, `2979cb6`), puis `CLAUDE.md`
  recréé en français (`76d8c0b`).
- **Commentaires du code** : dernières références chinoises remplacées par le
  français (`976aee4`).

## [0.9.0] — 2026-12-15

### Ajouté

- **Bascule bureau ↔ premier plan** depuis l'icône du tray (`cb46da2`, `291d9c9`)
  - clic gauche : soulève les zones au-dessus des fenêtres, un second clic les
    renvoie sur le bureau ;
  - montée **transitoire** par défaut : la fenêtre activée suivante repasse
    devant ;
  - option **« Garder au premier plan »** dans le menu du tray pour un maintien
    permanent ;
  - double-clic neutralisé (une seule bascule) et infobulle indiquant l'état
    courant et l'action du prochain clic ;
  - retour sur le bureau par reconstruction complète des zones, par le même
    chemin qu'au démarrage.
- **Presse-papiers d'icônes** : `Ctrl+C`, `Ctrl+X`, `Ctrl+V` entre zones (`921890a`).
- **Multi-sélection exclusive** et **suppression groupée** (`921890a`).
- **Touche `Suppr`** au clavier, confirmations de retrait, suppression (corbeille)
  limitée aux zones mappées, réessai des icônes (`76fde72`).
- **Navigation clavier** : flèches, `Maj+flèches`, `Début`/`Fin`,
  `Page préc.`/`Page suiv.`, `Entrée`, `Échap`, et « Nouvelle zone » depuis le
  menu d'une zone (`fe97c44`).
- **Annuler / rétablir** (`Ctrl+Z` / `Ctrl+Y`) pour les éditions d'icônes (`2367226`).
- **« À propos d'openFences »** dans le menu du tray : boîte de dialogue native
  avec icône, version, lien cliquable vers le dépôt GitHub et licence MIT ;
  version centralisée dans `version.h`, reprise dans les propriétés de
  l'exécutable (`582511f`).

### Corrigé et fiabilisé

- **Audit final de robustesse** : icône tray restaurée sur redémarrage de
  l'Explorateur, purge undo/presse-papiers, gardes des dépôts mappés,
  validation de `config.json`, gardes nulles du rendu (`9a71248`).
- **Gardes supplémentaires du rendu** : bitmaps Direct2D, `SetBackdrop`,
  `CopyWicToDib`, `Present` (`e3ef2f5`).
- **Audit `/W4` + `/analyze`** : suppression du code mort et des outils de
  diagnostic (`b174b08`).
- **Lien du dépôt dans « À propos »** : `TDN_HYPERLINK_CLICKED` fournit l'URL
  dans `lParam`, pas `wParam` ; le navigateur s'ouvre désormais au lieu du
  dossier Documents (`369f8fc`).

### Documentation

- **README réécrit en français** (`cf882e3`, `51f84cb`) : présentation,
  fonctionnalités, bascule bureau / premier plan, menu du tray complet,
  structure du projet.
- **Licence** : mention MIT conservée dans le README, fichier `LICENSE` retiré
  (`8a32785`, `22e8520`).

## [v0.9-stable] — 2026-12-14

### Point de départ

- État stable avant l'ajout des fonctionnalités ci-dessus (`80cbaba`).
