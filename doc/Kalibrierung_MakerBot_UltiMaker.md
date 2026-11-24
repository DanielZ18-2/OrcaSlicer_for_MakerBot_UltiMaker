# Filamentkalibrierung auf MakerBot- und UltiMaker-Druckern

Für Test 3 (Version 2026.12.0, Basis OrcaSlicer 2.5.2) dieses inoffiziellen
OrcaSlicer-Forks. Deutsche Fassung von
[Calibration_MakerBot_UltiMaker.md](Calibration_MakerBot_UltiMaker.md); beide haben
denselben Stand. Welcher Drucker zu welcher Klasse gehört, steht in
[SUPPORTED_PRINTERS.md](SUPPORTED_PRINTERS.md).

Eine Kalibrierung wirkt nur, wenn der Befehl, auf dem sie beruht, den Drucker erreicht.
Bei diesen Geräten hängt das vom **Ausgabeweg** ab, nicht vom Modell. Diese Anleitung sagt
je Weg, welche Kalibrierungen von OrcaSlicer wirken, in welcher Reihenfolge man sie
fährt und wohin jedes Ergebnis gehört.

---

## 1. Zuerst das Unangenehme: manche Menüpunkte tun hier nichts

| Kalibrierung | Beruht auf | Was in diesem Build passiert |
|---|---|---|
| **Pressure Advance** (Linie, Muster, Turm) | `M900` | Nur UltiMaker **S8** und **Factor 4+** haben eine Entsprechung (`M214`) und bekommen sie. UltiMaker **Original / Original+** erhalten `M900`; ob ihre Firmware darauf reagiert, hängt davon ab, wie sie gebaut wurde. Auf **allen anderen** Geräten ist die Einstellung im Filament-Reiter ausgeblendet und die Kalibrierung ausgegraut, weil die Firmware keinen solchen Befehl kennt. |
| **Input Shaping** (Frequenz, Dämpfung) | `M593` | Auf keinem MakerBot wirksam. Auf UltiMaker-Firmware nicht geprüft; von keiner Wirkung ausgehen. |
| **Cornering / Junction Deviation** | `M204`, `M205` | Keine Wirkung bei Legacy, Birdwing und der Method-Reihe. Die Method nimmt Beschleunigung nur aus dem Dateikopf, einmal je Datei, und lässt sich deshalb nicht je Lage kalibrieren. S8 und Factor 4+ nutzen stattdessen echten Ruck (`M215`, in m/s³), eingestellt im Prozessprofil; diese Kalibrierung deckt ihn nicht ab. Bei der Sketch-Reihe und den übrigen UltiMaker-Geräten erreichen die Befehle die Firmware; wie sie reagiert, ist am Gerät nicht geprüft. |

**Einen Ersatz für Pressure Advance gibt es nur bei der MakerBot-Legacy-Reihe mit
Sailfish-Firmware.** Er heißt `JKN_ADVANCE_K` / `JKN_ADVANCE_K2` und liegt im **EEPROM**
des Druckers. Gesetzt wird er mit ReplicatorG oder einem EEPROM-Editor, nicht aus dem
Slicer. Man kann OrcaSlicers Testobjekt trotzdem mehrmals drucken und den EEPROM-Wert
zwischen den Drucken von Hand ändern.

---

## 2. Die Ausgabewege und was durchkommt

| Befehl | Legacy → `.x3g` | Birdwing → `.makerbot` | Method → `.makerbot` | Sketch → `.makerbot` | UltiMaker S / Factor / 2+ Connect / 3 → `.ufp` | UltiMaker Original → `.gcode` |
|---|---|---|---|---|---|---|
| `M104` / `M109` Düsentemperatur | ja | ja | ja | durchgereicht | ja | ja |
| `M106` / `M107` Bauteillüfter | ja (nur an/aus) | ja | ja | durchgereicht | ja | ja |
| `M140` / `M190` Betttemperatur | ja | **einmal je Datei** | **einmal je Datei** | durchgereicht | ja | ja |
| `M141` / `M191` Kammer | nein | **einmal je Datei**¹ | **einmal je Datei**¹ | — | — | — |
| `M221` Flussfaktor | ja | nein | nein | durchgereicht | ja | ja |
| `M204` / `M205` Beschleunigung, Ruck | nein | nein | Beschleunigung **über den Dateikopf**, je Merkmal | durchgereicht | ja (`M215` Ruck bei S8 / Factor 4+) | ja |
| `M900` Pressure Advance | nein | nein | nein | nein | `M214` nur bei S8 / Factor 4+ | ja |
| `M593` Input Shaping | nein | nein | nein | nein | nein | nein |
| `G2` / `G3` Kreisbögen | nein | **Export verweigert**² | **Export verweigert**² | durchgereicht | ja | ja |

**„Einmal je Datei" heißt:** Bett- und Kammertemperatur stehen als ein einziger Wert im
Kopf der `.makerbot`-Datei. Ein Betttemperatur-Turm ist bei Birdwing und Method deshalb
unmöglich; die Betttemperatur mit mehreren Drucken kalibrieren.

¹ Nur, wenn das Filamentprofil die Kammerheizung einschaltet.
² Bogenanpassung aus lassen, wie in den mitgelieferten MakerBot-Profilen; der Export
bricht mit einer Fehlermeldung ab, statt die Bögen still wegzulassen.

**„Durchgereicht" heißt:** bei der Sketch-Reihe geht der erzeugte G-Code unverändert in
die `.makerbot`-Datei, bis auf die Verschiebung des Nullpunkts in die Bettmitte, und
allein die Firmware des Druckers entscheidet, was sie damit macht. Am Gerät nicht geprüft.

**Legacy-Lüfter:** Sailfish kennt keine Lüfterdrehzahl. Jeder Wert über null schaltet den
Lüfter voll ein.

**UltiMaker 2, 2+, 2 Go, 2 Extended und 2 Extended+ (UltiGCode-`.gcode`):** wie bei Cura
enthält die Datei keine Temperaturbefehle; der Drucker heizt nach dem Material, das in
seinem eigenen Menü eingestellt ist. Die Retraktion macht die Firmware (`G10` / `G11`),
Länge und Geschwindigkeit stehen im Drucker, und die Extrusion wird in mm³ geschrieben.
Auf diesen fünf Geräten haben OrcaSlicers **Temperaturturm und Retraktionstest deshalb
keine Wirkung**: Temperatur und Retraktion zwischen den Drucken am Drucker ändern
(Materialeinstellungen oder *TUNE* während des Drucks). Flussrate und maximaler
Volumenstrom wirken wie überall. 2+ Connect und 3 / 3 Extended bekommen `.ufp` und sind
nicht betroffen.

---

## 3. Was wo kalibrierbar ist

| Kalibrierung | Legacy | Birdwing | Method | Sketch⁵ | UltiMaker⁶ |
|---|---|---|---|---|---|
| Erste Lage / Z-Offset | ja | ja | ja | ja | ja |
| **Düsentemperatur (Turm)** | **ja** | **ja** | **ja** | **ja** | **ja** |
| **Flussrate, Durchgang 1 + 2** | **ja** | **ja** | **ja** | **ja** | **ja** |
| **Retraktion** | **ja** | **ja** | **ja** | **ja** | **ja** |
| **Maximaler Volumenstrom** | **ja** | **ja** | **ja** | **ja** | **ja** |
| Toleranz / Maßhaltigkeit | ja | ja | ja | ja | ja |
| Kühlung / Überhang | ja¹ | ja | eingeschränkt² | ja | ja |
| Betttemperatur (Turm) | ja | nein³ | nein³ | ungeprüft | ja |
| Pressure Advance | nein⁴ | nein | nein | nein | S8, Factor 4+ (`M214`); Original / Original+ `M900`, ungeprüft |
| Input Shaping | nein | nein | nein | nein | nein |
| Cornering / Ruck | nein | nein | nein | ungeprüft | ungeprüft |

¹ Nur an/aus, siehe oben. Mehrere Legacy-Geräte wurden ohne Bauteillüfter ausgeliefert.
² Für ABS und ASA lässt MakerBot den Bauteillüfter auf der ganzen Method-Reihe auf null;
die beheizte Kammer übernimmt das. Eine Kühlkalibrierung ist dort sinnlos.
³ Einmal je Datei, siehe Abschnitt 2.
⁴ Ersatz über `JKN_ADVANCE_K` im EEPROM, siehe Abschnitt 1.
⁵ Mit diesem Build wurde auf der Sketch-Reihe nicht gedruckt; „ja" heißt, dass die
Befehle geschrieben werden, die diese Kalibrierungen brauchen, nicht, dass das Ergebnis
geprüft ist.
⁶ Bei UltiMaker 2, 2+, 2 Go, 2 Extended und 2 Extended+ werden Temperatur und Retraktion
am Drucker eingestellt, nicht mit diesen Kalibrierungen; siehe Abschnitt 2.

**Der wichtigste Punkt dieser Tabelle:** die fünf fett gesetzten Kalibrierungen wirken auf
**jeder** Klasse. Sie ändern nur Geometrie, die beim Slicen berechneten Extrusionsmengen
oder die Düsentemperatur, und all das erreicht jede Klasse. Die eine Ausnahme ist die
UltiMaker-2-Familie, bei der Temperatur und Retraktion aus dem Drucker kommen (Fußnote ⁶).

---

## 4. Reihenfolge

Die Reihenfolge zählt. Jeder Schritt setzt die darüber voraus.

| | Schritt | Warum hier |
|---|---|---|
| **1** | Erste Lage und Z-Offset | Eine Frage der Maschine, nicht des Filaments. Eine schlechte erste Lage verfälscht jede spätere Messung. |
| **2** | **Düsentemperatur** | Legt die Viskosität fest. Fluss, Retraktion und Volumenstrom hängen davon ab. |
| **3** | **Flussrate, Durchgang 1** | Grobe Einstellung. |
| **4** | **Flussrate, Durchgang 2** | Feine Einstellung. |
| **5** | **Retraktion** | Erst sinnvoll, wenn Temperatur und Fluss stehen; beide ändern das Fädenziehen. |
| **6** | **Maximaler Volumenstrom** | Begrenzt die Geschwindigkeit. Braucht die endgültige Temperatur. |
| 7 | Kühlung und Überhänge | Materialabhängig, siehe Abschnitt 6. |
| 8 | Toleranztest | Abschlussprüfung, ohne eigene Einstellung. OrcaSlicer 2.5 hat keinen Toleranztest im Kalibrierungsmenü; ein Testobjekt nach Wahl drucken. |

**Eine Änderung je Druck.** Wer Temperatur und Fluss zugleich ändert und der Druck wird
besser, weiß nicht, welche der beiden es war.

---

## 5. Die Schritte im Einzelnen

### Schritt 1 — Erste Lage und Z-Offset

**Menü:** Kalibrierung → Z-Offset.

Der Test druckt Felder für die erste Lage in verschiedenen vorgegebenen Höhen
(voreingestellt 0,08 bis 0,32 mm in Schritten von 0,04 mm), jedes mit einem
aufgedruckten Fähnchen, das seine Höhe zeigt. Das Feld mit der saubersten ersten Lage
wählen und den Z-Offset des Druckers so ändern, wie der Dialog es sagt: um die Höhe des
Feldes minus die Höhe der ersten Lage im Prozessprofil.

**Wo der Offset eingestellt wird:**

- **Birdwing:** im Geräte-Tab unter *Globale Z-Offset-Kalibrierung* oder im Menü des
  Druckers. Der Tab nennt das Vorzeichen neben dem Feld. Ein zu großer Wert bringt die
  Düse zu nah an die Platte und kann Druckplatte oder Düse beschädigen; in kleinen
  Schritten ändern.
- **Method-Reihe:** im Menü des Druckers.
- **Legacy-Reihe:** über den EEPROM-Wert oder die Schraube am Z-Endschalter.
- **UltiMaker:** über das Nivellierverfahren des Druckers.

**Ziel:** eine erste Lage, deren Bahnen sich berühren, ohne dass seitlich Material
herausquillt.

### Schritt 2 — Düsentemperatur

**Menü:** Kalibrierung → Temperatur.

OrcaSlicer schreibt den Temperaturwechsel an jedem Abschnitt. Bei Birdwing und Method wird
daraus ein Temperaturbefehl im Werkzeugweg; das wurde an gesliceten Dateien gemessen.

**Startbereiche:** PLA 190–230 °C · PETG 220–260 °C · ABS/ASA 230–270 °C ·
Nylon 240–280 °C, in Schritten von 5 °C.

**Beurteilen:** die niedrigste Temperatur, bei der die Lagen noch fest verbunden sind und
sich keine Fäden bilden.

**Das Ergebnis gehört:** ins Filamentprofil, `nozzle_temperature` und
`nozzle_temperature_initial_layer` (die erste Lage meist 5 °C höher).

**Vorsicht beim Z18 und der Method-Reihe:** die Baukammer ist beheizt. Der Turm misst Düse
und Kammer zusammen; die Kammertemperatur zwischen den Versuchen gleich lassen, sonst sind
die Türme nicht vergleichbar.

### Schritt 3 und 4 — Flussrate

**Menü:** Kalibrierung → Flussverhältnis, erst *Durchgang 1 (Grob)*, dann *Durchgang 2 (Fein)*.

Das geschieht ganz im Slicer: OrcaSlicer sliced dieselbe Geometrie mehrmals mit anderem
`filament_flow_ratio`. Es wird kein besonderer Befehl geschrieben, deshalb wirkt es auf
jeder Klasse.

**Beurteilen:** das Feld, das am gleichmäßigsten aussieht, ohne Lücken zwischen den Bahnen
und ohne aufgeworfene Ränder.

**Das Ergebnis gehört:** in `filament_flow_ratio` im Filamentprofil.

**UltiMaker 2, 3 und S-Serie arbeiten mit 2,85-mm-Filament.** OrcaSlicers eigene
Bibliotheksfilamente sind alle 1,75 mm und bleiben wählbar; auf einem 2,85-mm-Gerät
extrudieren sie etwa das 2,65-fache der gewollten Menge. Orca warnt, wenn ein verwendetes
Filament nicht zum Durchmesser des Druckers passt; vor dem Start eines der
2,85-mm-Filamentprofile dieses Forks wählen.

**Vergleich mit MakerBot Print:** MakerBot Print rechnet das Material mit 1,77 mm
Filamentdurchmesser, die Profile dieses Forks mit 1,75 mm, etwa 2,3 % im Querschnitt (das
gilt nicht für die Sketch-Reihe, die MakerBot Print anders sliced). MakerBot sliced die
Standardlage des Z18 außerdem mit 0,204 mm, dieser Fork mit 0,20 mm. Beide Unterschiede
sind erwartet; vor einem Vergleich der Flusswerte herausrechnen.

### Schritt 5 — Retraktion

**Menü:** Kalibrierung → Rückzug.

**Das Ergebnis gehört:** die Retraktion ist in OrcaSlicer Teil des **Druckerprofils**. Für
einen Wert, der zu einem Filament gehört, die Überschreibungen im **Filamentprofil**
nutzen:

```
filament_retraction_length
filament_retraction_speed
filament_retract_restart_extra
```

Sonst behält der nächste Filamentwechsel die Werte, die für das vorige Material gefunden
wurden.

**Method-Reihe:** ihre Filamentprofile tragen schon eine Retraktionslänge je Material,
nach Cura. Ein nur im Druckerprofil eingetragenes Ergebnis wird davon überschrieben; im
Filamentprofil eintragen.

**Smart Extruder (Birdwing, Method):** sie haben eine eigene Steuerung, und sehr lange
Retraktionen werden nicht sauber ausgeführt. Klein anfangen und in kleinen Schritten
steigern.

### Schritt 6 — Maximaler Volumenstrom

**Menü:** Kalibrierung → Maximale Durchflussrate.

**Das Ergebnis gehört:** in `filament_max_volumetric_speed`.

**Warum das hier zählt:** es ist die eine Geschwindigkeitsgrenze, die auf jeder Klasse
wirkt, weil OrcaSlicer sie beim Slicen in die Vorschübe einrechnet. Beschleunigung und Ruck
fallen auf den Wegen Legacy und Birdwing weg und erreichen die Method nur als feste Werte
je Datei (Abschnitt 2); die Volumengrenze ist davon nicht betroffen.

**Legacy mit Werksfirmware:** hier ist schon die reine Druckgeschwindigkeit begrenzt, weil
die Werksfirmware keine Beschleunigungssteuerung hat. Der Volumenstrom wird selten der
begrenzende Wert sein.

---

## 6. Kühlung und Überhänge — nur wo es Sinn hat

MakerBots eigenes Z18-PLA-Profil fährt die Außenwand mit viel mehr Lüfter als den Rest des
Teils und die erste Lage mit vollem Lüfter. Für PLA und Silk-PLA auf dem Replicator Z18
bildet dieser Fork das mit einer niedrigeren Mindestlüfterdrehzahl und einer höheren
Überhang-Lüfterdrehzahl ab, die an jedem Überhang greift. Bei der Legacy-Reihe ist der
Lüfter für ABS aus.

**Kühlung für ABS und ASA auf der Method-Reihe nicht kalibrieren.** MakerBot lässt den
Bauteillüfter dort auf null; die beheizte Kammer übernimmt das.

**Silk-Filamente sind ein Fall für sich.** Am selben Testobjekt, auf derselben Maschine und
mit demselben Profil verlor Silk-PLA an Überhängen Kanten, wo normales PLA das nicht tat.
Silk-Mischungen brauchen eigene Filamentprofile mit langsameren Überhängen und mehr
Kühlung. Das ist weder ein Maschinen- noch ein Profilfehler.

---

## 7. Protokollvorlage

```
Filament ...............  Hersteller, Typ, Farbe, Charge
Drucker ................  Modell, Klasse, Firmwareversion
Düse ...................  Durchmesser, Typ (Smart Extruder / 1XA / Print Core ...)
Startprofil ............  Name

1  Erste Lage         Z-Offset ..............  erledigt am ....
2  Düsentemperatur-Turm .... bis ....         gewählt .... °C
3  Fluss, Durchgang 1 gewählt ....
4  Fluss, Durchgang 2 gewählt ....             -> filament_flow_ratio ....
5  Retraktion         Länge .... mm  Geschw. .... mm/s
6  Volumenstrom       .... mm³/s               -> filament_max_volumetric_speed
7  Kühlung            Lüfter min .... / Überhang ....
8  Toleranztest       Abweichung X .... Y .... Z ....
```

Bitte an ein Issue anhängen, wenn kalibrierte Werte gemeldet werden. An echten Maschinen
gemessene Werte fehlen den mitgelieferten Filamentprofilen am meisten.

---

## 8. Was diese Anleitung nicht behauptet

Für die Legacy-Reihe, Birdwing und die Method-Reihe stammt jede Aussage darüber, welche
Befehle durchkommen, aus dem Quelltext des Forks und aus der Befehlsliste von GPX.

Für die **Sketch-Reihe** und die **UltiMaker**-Geräte schreibt der Fork nur die Befehle,
die der Dialekt kennt (`M214` und `M215` bei S8 und Factor 4+, kein `M900` bei den übrigen
UltiMaker-Geräten außer Original / Original+, keine bei der Sketch-Reihe). Ob die Firmware
darauf reagiert, ist für diese Modelle am Gerät nicht geprüft. Bevor man sich dort auf
Pressure Advance oder Cornering verlässt, die erzeugte Datei nach `M900`, `M214`, `M204`,
`M205` oder `M215` durchsuchen und den Drucker beobachten.

Gedruckt wurde während der Testbuilds nur auf dem Replicator Z18 und dem Replicator 2X.
Kein UltiMaker-Gerät, keine Method und keine Sketch stand zur Verfügung.
