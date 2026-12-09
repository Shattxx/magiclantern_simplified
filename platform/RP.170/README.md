# Magic Lantern — Canon EOS RP, firmware 1.7.0 (expérimental)

Portage personnel de Magic Lantern (base : magiclantern_simplified, branche `dev`) pour l'EOS RP en firmware **1.7.0**.

> **Expérimental.** Testé sur un seul boîtier. Utilisation à vos risques : en cas de blocage, retirer la batterie.
> Rien n'est écrit dans la mémoire flash de l'appareil : toutes les modifications du firmware Canon se font en RAM
> (remappage de pages ROM) et disparaissent à l'extinction.

## Fonctions

| Menu | Fonction | État |
|---|---|---|
| Movie > Rec time limit | Lève la limite de 29:59 des vidéos MP4. **4 h par défaut**, appliqué 5 s après l'allumage | testé |
| Movie > ALL-I (RP) | Débit ALL-I pour la vidéo MP4 | testé |
| Movie > RAW video (RP) | Vidéo RAW en MLV **lossless** (encodeur CRX de Canon), FHD et 4K (3728x2008, 1 image sur N) | testé |
| Shoot > H burst (RP) | Rafale H (1er rideau électronique) : 5,0 → **5,5 i/s** en One-Shot | testé |
| Debug > RAW probe / DAF probe | Sondes de diagnostic (lecture seule) | outils |

Réglages au démarrage : RAW video **OFF**, **10-bit**, compression verrouillée en **Lossless**, rafale H sur Canon.

Les clips RAW lossless se convertissent sur PC avec un décodeur CRX → MLV (non inclus ici).

## Compilation

```
cd platform/RP.170
make
```

Produit `build/autoexec.bin` et `build/RP_170.sym` (à copier dans `ML/modules/`). La carte doit être rendue
démarrable (drapeaux `EOS_DEVELOP` / `BOOTDISK`) et le boot flag activé sur l'appareil, comme pour les autres
appareils DIGIC 8 de Magic Lantern.

## Modifications hors de `platform/RP.170`

- `platform/Makefile` : ajout de `RP.170`.
- `src/fw-signature.h` : signature du firmware 1.7.0.
- `src/gui.c` : point d'entrée faible `handle_gui_event_early()` (déclencheur de la vidéo RAW).
- `src/menu.c`, `src/bmp.c` : le menu est redessiné sous `BMP_LOCK` et la copie RGBA vers l'écran attend ce verrou
  (supprime le clignotement du menu, surtout au changement d'onglet).

## Fichiers Canon

Aucun fichier Canon (firmware, dump ROM) n'est inclus ni nécessaire pour compiler.
