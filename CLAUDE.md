# openFences

Alternative open source à Stardock Fences : organisez le bureau Windows en
zones. Outil natif C++/Win32, portable, sans dépendance.

## Architecture

- **Langage** : C++20 (MSVC, Visual Studio 2017 ou plus récent)
- **Fenêtres** : Win32 natif ; fenêtres enfants `WS_CHILD` hébergées sous la
  liste d'icônes du bureau (le `SysListView32` de l'Explorateur)
- **Rendu** : Direct2D + DirectWrite + WIC, `WS_EX_LAYERED` +
  `UpdateLayeredWindow`
- **Sérialisation** : nlohmann/json, configuration `config.json` à côté de
  l'exécutable
- **Build** : CMake 3.20+, MSVC, x64, `/MT` (CRT statique)
- **Produit** : un seul exe portable (~626 Ko), aucune dépendance externe
- **Réseau** : aucune connexion ; deux règles de pare-feu de blocage
  (entrant/sortant) ciblent l'exécutable et sont vérifiées à chaque lancement

## Fichiers source (`cpp/src/`)

| Fichier | Rôle |
|---|---|
| `main.cpp` | Entrée, icône du tray, gestion du bureau, fenêtre propriétaire |
| `fence_window.cpp` | Fenêtre de zone : création, drag, resize, repli, renommage, menus, sélection, presse-papiers |
| `render.cpp` | Pipeline Direct2D : verre dépoli, bordure, texte, icônes, mise en page |
| `context_menu.cpp` | Menus Fluent dessinés maison (aspect Windows 11) + fermeture par hook |
| `settings_panel.cpp` | Panneau de réglages d'apparence |
| `config.cpp` | Persistance JSON, sauvegarde automatique, démarrage avec Windows |
| `firewall.cpp` | Règles de pare-feu Windows (blocage entrant/sortant) |
| `explorer_sort.cpp` | Comparaison de tri des éléments shell |
| `icon_extract.cpp` | Extraction des icônes shell |
| `menu_icons.cpp` | Glyphes vectoriels des menus |
| `version.h` | Version de l'application (source de vérité) |
| `app.rc`, `app.manifest`, `resource.h` | Ressources et manifeste |

## Compilation et exécution

```bash
cmake -S cpp -B cpp/build -G "Visual Studio 17 2022" -A x64
cmake --build cpp/build --config Release --target openfences
cpp/build/Release/openfences.exe
```

Contrôles qualité : compilation `/W4` sans avertissement, puis analyse
statique MSVC `/analyze`.

## Conventions

- **Langue** : interface et commentaires en français, identifiants en anglais.
- **Commentaires** : ne pas expliquer « quoi » (le nom documente), seulement
  « pourquoi ».
- **Chemin chaud** : aucune allocation tas par frame ; caches de pinceaux et de
  ressources réutilisés (`SetColor` plutôt que recréer).
- **RAII** : toute ressource GDI / Direct2D / WIC est libérée à la destruction
  de la fenêtre.
- **UI centralisée** : couleurs, espacements, polices en constantes globales ;
  pas de valeur en dur.
- **`config.json` rétrocompatible** : toute nouvelle clé est lue avec une
  valeur par défaut.
- **Actions destructives** : toujours une confirmation dont le bouton par
  défaut est « Non ». « Supprimer » ne touche aux vrais fichiers que pour les
  zones mappées à un dossier ; une zone normale ne fait que « Retirer de la
  zone ».
- **Version** : modifier `cpp/src/version.h` (source de vérité), puis
  répercuter dans `cpp/CMakeLists.txt`, `cpp/src/app.rc` et `CHANGELOG.md`.
- **Progression** : une fonctionnalité à la fois ; compiler, déployer, faire
  tester, puis committer.
