![Maximus Audio — Studio pour Windows x64](./banner.png)

<p align="center">
  <a href="#radio">Enregistrer la radio</a> ·
  <a href="#studio">Visiter le studio</a> ·
  <a href="#windows">Premiers pas</a> ·
  <a href="#english">English</a>
</p>

**Maximus Audio** réunit un lecteur multimédia et un studio de réglage du son pour Windows. Lancez une station, écoutez un album sur votre réseau ou ouvrez une vidéo. Pendant la lecture, vous pouvez afficher les paroles, passer en plein écran ou régler le volume de chaque application.

| 8 onglets | 26 visualisations | 8 modes de sortie |
| :--- | :--- | :--- |
| Du lecteur au mélangeur, dans une même fenêtre. | Du spectre classique aux aurores boréales, avec vos propres couleurs. | Du casque binaural aux enceintes de salon, avec le pack d’effets. |

<a id="radio"></a>
## Enregistrer une émission de radio

1. Dans **Lecteur → Radio**, choisissez une station ou collez son lien direct, puis lancez la lecture.
2. Cliquez sur **Enregistrer** sous le visualiseur. Le compteur indique le temps écoulé.
3. Cliquez sur **Arrêter REC** pour conserver l’émission sans interrompre l’écoute.

[![Le lecteur enregistre la station de démonstration Aurora FM. Le bouton Arrêter REC et le compteur sont visibles.](./screenshots/radio.png)](./screenshots/radio.png)

*Capture du lecteur pendant un test local. Les stations de démonstration ne sont pas fournies avec l’application.*

Le lecteur crée le sous-dossier **Radio** dans votre dossier **Musique** de Windows. Le nom réunit la station et l’heure de début, par exemple `Aurora FM - 2026-12-19 20-15-00-025.mp3`. Une pause, un changement de station ou de source, ou la fermeture complète de l’application termine l’enregistrement.

> **Seule la radio est enregistrée.** Le lecteur ouvre une seconde connexion à la station et garde le format d’origine, sans capter le micro, les notifications ni les effets de sortie. Cette connexion consomme de la bande passante et peut être décalée par rapport au son entendu.

Les flux directs compatibles comprennent MP3, AAC/ADTS, FLAC et Ogg Vorbis/Opus. Les lecteurs web intégrés et les listes HLS ne sont pas enregistrés. Respectez les droits de diffusion et n’enregistrez que les contenus autorisés.

<a id="studio"></a>
## Visiter le studio

Cliquez sur une capture pour l’agrandir.

| Son spatial 3D | Égaliseur et profils |
| :--- | :--- |
| [![Éditeur de pièce, enceintes et position d’écoute](./screenshots/spatial.png)](./screenshots/spatial.png) | [![Égaliseur graphique et sélection de profil](./screenshots/equalizer.png)](./screenshots/equalizer.png) |
| Placez les enceintes et l’auditeur sur le plan. Ajustez la taille de la pièce et les matériaux pour voir évoluer les distances et la réverbération. | Dessinez votre courbe, rappelez un profil ou partez d’une correction adaptée à votre casque avec Auto EQ. |
| **Visualiseur** | **Karaoké** |
| [![Spectre Disco et réglages de couleur](./screenshots/visualizer.png)](./screenshots/visualizer.png) | [![Paroles synchronisées et aperçu du karaoké](./screenshots/karaoke.png)](./screenshots/karaoke.png) |
| Choisissez un style et une palette. Double-cliquez sur l’icône près de l’horloge pour passer en plein écran. | Affichez les paroles dans le visualiseur et ajustez leur décalage si le chant commence trop tôt ou trop tard. |

<details>
<summary><strong>Effets audio : séparer les réglages du micro et des enceintes</strong></summary>

Appliquez, par exemple, du chorus au microphone sans modifier la musique. Pour la sortie, réglez la balance, passez en mono, inversez les canaux ou ajustez le plafond du limiteur.

[![Effets avec commandes distinctes pour le micro et la sortie](./screenshots/effects.png)](./screenshots/effects.png)

</details>

<a id="windows"></a>
## Premiers pas sous Windows

**Le studio seul** suffit pour écouter, enregistrer une radio et afficher les visualisations. Après installation, ouvrez Maximus Audio depuis le menu Démarrer. La fenêtre s’ouvre sur le lecteur. La croix masque le studio près de l’horloge : la radio continue. Pour quitter, faites un clic droit sur l’icône, puis choisissez **Quitter**.

**MaximusAPO**, le pack d’effets facultatif, traite le son des applications sur les périphériques compatibles. Sous Windows 11 24H2 ou version ultérieure, après installation du pack, sélectionnez Maximus Audio dans les améliorations audio du périphérique souhaité.

Ce dépôt présente l’application et ses captures. Il ne contient ni installateur ni code source.

<a id="english"></a>
## English

Maximus Audio is a native Windows x64 media player and sound studio. Play local files, network media and internet radio, display synchronized lyrics, or go full screen with one of 26 visualizers. The optional MaximusAPO effect pack adds system-wide processing on compatible devices.

To save an authorized live stream, open **Player → Radio**, start a station and select **Record → Stop REC**. The original audio goes into **Music\Radio**, without microphone or desktop audio. This repository is a screenshot tour, not an installer or source distribution.
