# Shadow Man Remastered (thoth_x64.exe, Build 2022-11-27) – Analyse-Notizen

- Engine: Nightdive KEX3 ("kex3_thoth"), x64, D3D11/Vulkan, SDL2, Steam API.
- Spieldaten: ShadowManEX01-05.kpf = unkomprimierte ZIPs (Levels, Meshes, Cutscenes .cut, items.txt, Shader, Audio, HD-Texturen). Keine Skript-VM: Spiellogik ist C++.
- Mods: Ordner `mods/`, .kpf ohne Kompression.
- Netzwerk: kexNetwork (BSD-Sockets + Steam), kexSocialLobby (Steam-Lobbys), Voice. Konsolenbefehle `connect`, `connectip` vorhanden.
  - `connectip` -> "Network interface is not configured for this game": Check auf globalen Zeiger 0x140D821E0 (Game-Network-Interface, vtable). In .text nur Lesezugriffe, nie gesetzt -> Shadow Man registriert kein Netz-Interface. Eigene Mod-DLL müsste eines bereitstellen.
  - String-Funktion bei 0x1401F3470 (Cmd-Handler), "Hosting a network game" referenziert bei 0x1402B58B9.
- RTTI vorhanden (317 kexShadowMan*-Klassen, siehe klassen.txt): kexShadowManPlayer (vtable 0x140725160), kexShadowManGameInstance (vtable 0x1406EAA20), kexShadowManObject/SimpleObject-Basis, 54 kexShadowManAI*-Gegnerklassen, Projectile-Klassen, Inventory, SaveManager, CameraMgr.
- Zwei Instanzen gleichzeitig starten: funktioniert (vom Nutzer getestet).
- DLL-Einstieg: Spiel lädt xaudio2_9redist.dll / SDL2.dll aus dem Spielordner -> Proxy-DLL möglich.
- Tools: xref.py (String-Xrefs), index.py (RIP-relative Referenz-Index), rtti.py (vtables aus RTTI). Ghidra-Download über GitHub war in der Cloud-Umgebung blockiert.

## Schritt 2 (Ergebnisse 2026-12-13)
- Proxy-DLL `xaudio2_9redist.dll` -> leitet an `xaudio2_9redist_orig.dll` weiter. Install/Uninstall per .bat. Funktioniert.
- kexShadowManPlayer: Größe 0x1D680. vtable-Slots: 0 = Klasseninfo, 1 = Destruktor (scalar deleting), 2 = ?, 3 = Init (speichert this in globalem Zeiger).
- Globaler Spielerzeiger: RVA 0xF617D8 (0x140F617D8). Objekt wird bei Levelwechsel neu angelegt.
- Layout: +0x18 Blickwinkel (Radiant), +0x20/+0x24/+0x28 Position (x, y=Höhe, z). Matrix (Rotation+Translation) bei +0x50..+0x8C, Translation dupliziert bei +0x80. Weitere Kopien der Matrix bei +0x90, +0x1C0, +0x200.
- Konsolenausgabe: Print(RVA 0x202300)(console @ RVA 0xC8DE50, msg) – 358 Aufrufer nutzen dieses Objekt; Aufruf aus Spieler-Slot-3 erschien aber nicht in der Konsole (offen).

## Schritt 3a/3b (2026-12-13)
- Netzwerk: eigene UDP-Verbindung (Winsock), 20 Pakete/s, Port 27915, `coopmod.ini` (mode auto/host/client, host_ip, port). Auto: erste Instanz bindet Port = Host. Logs: coopmod_host.log / coopmod_gast.log. Funktioniert lokal mit zwei Instanzen.
- Pause im Hintergrund: Konsolen-Cvar `g_disableWindowUnfocus 1` (bleibt gespeichert).
- Geisterfigur: Konsolenbefehl `spawnobj anims/mike/mike.msh anims/mike/textures` (schaltet Cheats an!). Handler 0x140337C30, Zeiger darauf in .data bei RVA 0xC9CE40. Objektfabrik 0x140331490 (Objektgröße 0x290), Zeiger bei RVA 0xC9CE50 – beide gehookt, um das erzeugte Objekt zu erfassen.
- Simple-Object-Layout: +0x14/+0x18/+0x1C Rotation, +0x20/+0x2C/+0x38 Position (3 Kopien), +0x44 Skalierung, +0x50..+0x8F Matrix, +0xD0/+0xD4 Raum/Sektor, +0x108/+0x110 Mesh/Texturen.
- UpdateTransform(obj) = 0x140331570: baut Matrix aus Rotation/Position neu. Nach Positionsänderung aufrufen -> Geist bewegt sich sichtbar. FUNKTIONIERT (getestet).
- Offen: Spawn ohne Konsole/Cheats, Animation (T-Pose), Raum-Wechsel (+0xD4), Glättung, Aufruf aktuell aus Worker-Thread (Race mit Renderer).

## Schritt 3c Partner automatisch (2026-12-13) – funktioniert
- Spiel-Thread-Hook: IAT-Einträge SDL_PumpEvents (RVA 0x64B500) und SDL_PollEvent (RVA 0x64B5A8) umgebogen -> game_tick einmal pro Frame im Hauptthread.
- Konsolenbefehl ausführen: ExecCmd = 0x1401B0830(unused, const char* text, int flags=0, r9, void* 5.Arg=NULL). 5. Argument MUSS NULL sein (sonst Assert index < m_dwLength).
- Cheats: EnableCheats 0x1402EA6F0 setzt Bit0 in [*(0x140D837D0)+8] und Bit3 in GameFlags(0x1402E98B0())+0x40. Vor spawnobj Cvar-Bit setzen, danach beides zurückschreiben -> keine Cheat-Markierung.
- Hauptmenü hat auch einen Spieler (x=232 y=13.9 z=-3469.1) -> dort nicht spawnen (sonst Assert).
- Level-Objekte laden: 0x140320D30, Aufrufe bei 0x1402E8068 (InitializeGameLevel) und 0x1402EC7FC (Neustart nach Tod). Beide Calls über Sprungbrett nahe dem Image gehookt -> Geist verwerfen, danach neu spawnen.
- GameFlags+0x34 ist NICHT die Levelnummer (immer -1). Level-ID noch offen.
- Tod in Liveside -> Deadside; Tod in Deadside -> Levelanfang. Beide Spieler landen am selben Startpunkt (Geist steckt in eigener Figur).

## Punkt 2 (2026-12-13) – funktioniert
- Levelnummer = GameFlags+0x2C (ecx-Argument von 0x140320D30). Level-Tabelle bei 0x1406B2170, 0xE8 Bytes pro Eintrag, +8 = Name. Liveside-Start z.B. 0, Deadside 12.
- Partner im anderen Level: Geist auf y=-100000 schieben.
- Glättung: exponentiell (k = dt*12), Snap bei > 600 Einheiten.
- Levelwechsel-Hooks (Pre-Hooks, Sprungbrett nahe Image): call 0x1402E5A39 -> 0x1402E76B0 (Abbau + InitializeGameLevel), call 0x140344BA9 -> 0x1402EC5E0 (Neustart), plus Objekt-Laden 0x1402E8068/0x1402EC7FC -> 0x140320D30. Behebt Absturz beim Teleport.
- Nach Levelwechsel in die Liveside sieht der Geist-Mike verzerrt aus (kein T-Pose mehr) – vermutlich falsche Skin/Bone-Daten für das nackte mike.msh. Wird mit Punkt 3 (Animationen) ersetzt.

## Punkt 3 Animationen – Zwischenstand (2026-12-13)
- Diagnose-Aufnahme (coopmod.ini diag_dump=1) -> coopmod_anim_host.bin (150 x Spielerobjekt, 10 Hz).
- Animations-Komponente (Körper) bei Player+0x368 (ca. 0x1A0 Bytes, kein vtable):
  - +0x380 (=comp+0x18) Animations-ID (z.B. 241/306 Stehen, 25 Laufen)
  - +0x368 (=comp+0x0) aktueller Frame (float), +0x3D0 Frame (int), +0x3D4 Zeit, +0x3DC Ticks
  - +0x36C/+0x370 Blend-Gewichte, +0x374 Blend-Dauer
  - comp+0x48 (+0x3B0) = Besitzer (Player)
- Zwei weitere Komponenten (vermutlich Hände/Waffen): Player+0x1D1D0 und +0x1D410, jeweils mit Rückzeiger auf +0x368.
- Player+0x4D0 -> &Komponente(+0x368); Player+0x488 -> Player.
- Funktionen: Init/Link 0x1402C4F20(comp, {sub1, sub2}), SetAnimSet 0x1402C5C10 (58 Aufrufer), PlayAnim 0x1402C5E20(comp, animId, float blend, int flags, byte) – 661 Aufrufer (auch KI-Gegner nutzen dieselbe Komponente!).
- Player::LoadAnims 0x140459100: lädt "anims/ns_shad/shadowman.anims" via Ressourcen-Lader 0x1402E0D20, dann SetAnimSet für alle drei Komponenten.
- Charakter-Formen-Tabelle 0x1406B7460 (je 3 Zeiger: msh, skn, Texturen): Index 0 shad, 1 mike, 2 mike_marco, ...; Player+0x1D184 = Formindex.
- Player+0x1B0: kexInterpolant<kexMatrix> (Render-Matrix-Interpolation).
- OFFEN: Wie der Renderer Skelett-Pose für ein Objekt bekommt (Verbindung Objekt -> Anim-Komponente). Idee A: eigene Anim-Komponente für den Geist anlegen und mit Partner-Anim-ID/Frame füttern. Idee B: Spieler-Renderfunktion ein zweites Mal mit Partner-Matrix/-Pose aufrufen.

## Punkt 3: Animierter Partner (gelöst, 13.12.)
- RenderSkinned 0x140497350 baut nur einen Eintrag (0xB0) in eine Liste; die GPU nimmt die Knochenhaltung NICHT aus comp+0x180, sondern aus einem pro Bild gemappten Skin-Slot-Puffer.
- Skin-Slot: comp+0x198 (uint16, ab 1). Vergabe 0x1402CA4C0(Pool 0x140D8B668, 0, &id). Pufferzeiger *0x140D8B6A8 (pro Bild bei 0x1402E6A2F gemappt), Slot = buf + (id-1)*0x2000, 128 Einträge à 0x40.
- Eintrag: Quaternion(x,y,z,w) aus Knochen+0x10, Position aus Knochen+0x40 (Weltkoordinaten), 0, dann zweites Paar (Knochen+0x50/+0x80, meist gleich, evtl. Vorbild für Bewegungsunschärfe).
- Geschrieben von SkinUpdate 0x1402C7180(comp) in den Animations-Jobs 0x140329F90 (Aufruf bei 0x1402E6A3A). Hook dort: nach den Jobs Partner-Slot füllen.
- Lösung: Jedes Spiel quantisiert die eigenen Slot-Einträge (Quaternion*32767, Position relativ zur Spielerposition *8, int16) und schickt sie mit (Paket v3, ~1 KB). Empfänger schreibt sie in einen eigenen Slot an die Partnerposition und zeichnet nach dem Spieler ein zweites Mal RenderSkinned(…, Kopie der comp mit +0x198 = eigener Slot, +0x180 = Daten).
- spawnobj-Geist (0x290 Bytes) ist ein starres Modell ohne Skelett, nicht animierbar.
- Fernsteuerung für Tests: coopmod_cmd.txt im Spielordner -> Konsolenbefehle (z. B. "screenshot", mit cl_saveScreenshotUserDirectory 0 / cl_saveScreenshotsAsJPEG 1 landen shotNNN.jpg im Spielordner).
- Offen: Waffe/Anbauteile des Partners, Interpolation der Haltung zwischen Paketen (20 Hz), Partner-Bounds (Culling nutzt noch die eigenen Knochen).
- Waffen/Handmodelle: starre Modelle über 0x1404967B0(liste, obj), Aufrufe aus 0x14047C8B9 / 0x14047CA4E / 0x140474A13. Weltmatrix obj+0x200 (Zeilen, Translation +0x230), Vorbild-Matrix +0x130. Partnerkopie: Matrix relativ zum nächsten Knochen der eigenen Haltung, dann auf denselben Knochen des Partners (R = qPartner * conj(qEigen)). Zeigt vorerst die eigenen Waffen-Modelle.
- Haltung wird zwischen zwei Paketen interpoliert (nlerp Quaternion, lerp Position), 1 Paket Verzögerung. Culling: Kopie der comp bekommt Knochen-Array (+0xC0) mit Partner-Positionen.

## Punkt 4a: Gegnerschaden (14.12., funktioniert)
- Gegner: Leben float +0x2D8, ausstehender Schaden float +0x2D4, Trefferart int +0x364/+0x368/+0x36C, Zustand +0x300 (14 = betaeubt, 0 = tot).
- Treffer setzen +0x2D4 in 0x14035CEB0 (plus +0x368/+0x364). Verarbeitung pro Tick in 0x14035D1C0 (37 Aufrufstellen, alle gehookt).
- Sync: eigener Schaden (Leben sank) -> Ereignis (Klasse, Spawnposition, Schaden, Trefferart) ueber zuverlaessigen Ereigniskanal (Paket v4, ack/Wiederholung).
  Empfaenger speist es beim naechsten Tick des Gegners mit gleicher Klasse und Spawnposition (< 32) als ausstehenden Schaden ein.
- Offen: Gegner, die beim Empfaenger nicht aktiv sind (30 s Warteschlange), Schaden zwischen Gegnern doppelt, Positionen/KI laufen getrennt.

## Punkt 4b: Gegnerpositionen, Animation, Geschosse (14.12.)
- Besitzer = naeherer Spieler (Hysterese 150). Besitzer sendet bis zu 24 Gegner (die dem Partner naechsten): Klasse, Spawn, Position, sichtbare Drehung (atan2 aus Weltmatrix +0x200: Zeile0 = cos,0,sin), letzte Animation.
- Fremde lebende Gegner: Bit 0x04000000 in +0x290 waehrend des Ticks -> Denken (vtable+0x38) uebersprungen; Schaden via 0x14035D1C0 manuell, +0x2D4 danach 0.
- Nach dem Tick: Position/Winkel setzen und Weltmatrix +0x200 drehen + Translation +0x230 setzen (Darstellung nutzt die Matrix).
- SetAnim 0x1402C5E20(comp, anim, blend, loop, force) inline gehookt (15 Byte Prolog): eigene Aufrufe merken/senden, fremde blockieren, Besitzer-Animation abspielen.
- FireWeapon 0x14025EF10(quelle=[Figur+0x1A8], ...) an 60 Aufrufstellen gehookt: fremde Gegner feuern lokal nicht (Rueckgabe NULL; Stelle 0x1403C8EFF ausgenommen, nutzt Rueckgabe ungeprueft).
- Offen: Gegnergeschoss beim Zuschauer unsichtbar (nur Optik). Loesung spaeter: harmloses Geschoss erzeugen (Treffer auf lokalen Spieler verwerfen).
- Diagnose: diag_actors=3 -> Gegnertabelle jede Sekunde; coopmod_cmd_host.txt / coopmod_cmd_gast.txt fuer gezielte Befehle.

## Punkt 4c: Gutschriften, Dark Souls, Lebensenergie (getestet ok)
- Ressourcen-Objekt 0x140DB21E0: int-Werte bei +0x1C+art*4; 0x14032D120 Add (Inline-Hook), vt+0x10 Get, vt+0x40 Set. Art 8 Cadeaux, Art 3 Schattenstufe*1000.
- Cadeaux-Pausemenue: Inventar (0x140310A60) vt+0xE8 = Zaehler je Level 0x140D91FE0 + Neuzaehlung 0x1403106A0.
- Dark Souls: Mgr 0x1402E0AA0 (+8 Anzahl, +0x18 Bitfeld, +0x20 Groesse), Tabelle 0x140D8B970 (20x{Griff,Index}), Einsammeln 0x1402DFB90 (Aufruf 0x1402DC9F2), Soul-Knoten 0x1402DE490. Beim Partner: Buchhaltung manuell, Knoten entfernen (nicht +0x20B8, sonst fliegt die Soul zum lokalen Spieler).
- Govis = feste Objekte, nie Marionette (blinkten sonst).
- Munition 0x140339530 (Kill 0x33966E), Lebensenergie-Pickup 0x1403396A0 (jmp Kill 0x33978F).
- Lebensenergie-Kugeln: eigenes System, Funktionstabelle-Eintrag 0x1406B55F0 -> 0x1403D5CE0(obj): +8 Pos, +0x60 eingesammelt, +0x44/+0x48=80 Ausblenden, +0x68 Art. Ereignis kind 5.
- Ereignisse: kind 3 Gutschrift, 4 Dark Soul, 5 Lebensenergie. COOP_VERSION 8.

## Punkt 4d: Geschosse sichtbar (getestet ok)
- FireWeapon 0x14025EF10(quelle, ziel, waffe 0..62, pos*, richtung*, a6, ohneRueckstoss, ohneMunition). Geschoss: +8 Pos, +0x20 Geschw., +0x70 Quelle, +0x78 Ziel, +0x80 Waffenbeschreibung (Tabelle 0x140C8E260, 0x40 je Waffe).
- Treffer: 0x14035CEB0(ziel, geschoss) (Inline-Hook, 15 Byte). Ereignis-Rueckrufe der Geschossarten in Tabellen 0x1406D5D40 ff.
- Sender: Schuss des eigenen Mike oder eigener Gegner -> kind 6. Empfaenger: FireWeapon(NULL, NULL, ...,1,1) als Geister-Geschoss, Treffer verworfen. COOP_VERSION 9.
- Topf/Fass/dbarrel: Objekt-Rueckruf 0x140311C10 (fuer Punkt Toepfe).

## 4e. Waffen beim Partner, Calabash (Stand 14.12.)
- Handwaffen: Zeichenaufruf 0x140474A13 (Sprung 0x474A07 per NOP erzwungen), Sonderobjekte 0x47C8B9/0x47CA4E. Modellkennung = Groessen am Modell (+0x10, +0x28, +0x58). Paket: wvis (Bits je Hand), whash[4]; COOP_VERSION 15.
- Abbild je Waffe (0x300 Byte) + Lage relativ zum naechsten Knochen; ohne eigene Waffe zeichnet weapon_partner_free() in die Liste 0x140CD8030.
- Einschraenkung: Modell muss auf dem jeweiligen PC einmal ausgewaehlt worden sein.
- Calabash: FireWeapon ohne Quelle von 0x467C31 -> wird jetzt gesendet; Folgegeschosse (Blast, Waffe 10) entstehen beim Partner aus seinem Geister-Geschoss und sind ebenfalls Geister.

## Feinschliff-Liste (spaeter)
- Violator beim Partner: eigener Zeichenweg 0x140474470 -> 0x140473EE0 -> 0x140496E00 (zwei Durchgaenge), Waffen-Nr. 0x1E.
- Enseigne-Aura: Einzel-Effekt mit globalem Zustand (Tabelle 0x1406B5910 -> 0x1403CA180), braucht zweite Instanz fuer Partner.
- Schattenwaffe-Aufladeeffekt beim Partner.
- Waffenmodelle schon beim Levelstart erfassen.
- Diagnosen entfernen (DIAG Ressource, Schuesse, bewegte Objekte, GOVI, WDIAG, DIAG Modell, Calabash-Diagnose).

## 4f. Namen und Teddy-Karte (fertig, getestet)
- Namen über Köpfen: Hook Aufruf 0x1402E6E26, Kamera 0x2D4870, Höhe +140. Name aus coopmod.ini `name=`.
- Teddy: Hook Aufruf 0x14030ED92 -> 0x30D4E0(i,x,y,&tex). Kachel = Mitte (x,y), 44x32, Skalierung 0x140D837FC/F8.
  Tabelle 0x140D92038, 0x18 je Kachel, +0xC = Levelnummer (= GameFlags+0x2C). Textposition x = 320 + (x-20-320)*SX/SY + 9.
- Schrift: Spiel-Schriften (TTF) bei 0x140F5EDF0 + i*8 (14 Stück, 1 = Chalkie). ini `schrift=` (Standard 1), `schrifttest=1` zeigt Proben.
- Namens-x auf 4:3-Textfläche: 320 + nx*320*(Py/Px)*0.75 (Breitbild-Korrektur). Vom Nutzer bestätigt.
- Violator (fertig, getestet): Hook der Aufrufe 0x14047473A/0x1404748C6 -> 0x140474470(obj, Handmatrix, Winkel, sichtbar).
  Kennung VIOL_ID(h)=0x7101A700+h, Lage relativ zum Knochen (meist 9) gemerkt, Klingenwinkel obj+0x1C im Paket (wspin, Version 17).
  Partner zeichnet mit einer Kopie (0x300 Bytes) des Handobjekts, da das echte beim Wegstecken geloescht wird.
- Enseigne-Aura (fertig, getestet): Effekt Typ 0x2C (Tabelle 0x1406B5390 + Typ*0x20, Denken 0x1403CA180 per Tabellenzeiger gehookt),
  erzeugt ueber 0x1403E60A0(0x2C, pos, base+0xF354D0, 0, 0, 0, zero16, sektor). Aktiv-Bit + Hand im Paket wpad[0].
  Partner-Instanz ohne Waffenbezug (+0xB8 = NULL, Original wuerde abstuerzen); Werte +0x8C/+0x90/+0x94 nachgebildet.
  Modus 1 (Remaster): sichtbares Netz von 0x1403C9800 an Handknochen-Matrix (Modell+0x428+Knochen*0x180+0x10, Knochen 9/13);
  dafuer Matrix kurz auf Partnerhand setzen, Ersatz-Waffenbezug (+0x28=4, +0x30 -> +0x120=Hand), Original-Denken, zuruecksetzen.
  Einschraenkung: nur ein Aura-Netz, bei gleichzeitiger Nutzung sieht man nur die eigene.
- Schattenwaffe (fertig, getestet): Ladeeffekt 0x140473A90(-, Handmatrix, Winkel, &{16,0,-9|12}, (int)Ladung), Ladung float bei
  0x140F62EE8 + Hand*4 (kann > 3 werden), im Paket wcharge[2] (Version 18). Handmatrix des Partners ueber partner_bone_matrix (Knochen 9/13).
  Geladener Schuss: Geschoss (Waffe 1) liest Haltezeit ms aus 0x140DB220C beim Erzeugen; im Ereignis vt-Bits 16..31 mitgeschickt
  und beim Geister-Schuss kurz eingesetzt.

## 5. Aufraeumen und Steam (15.12.)
- Diagnose-Log nur mit coopmod.ini diag_log=1 (Filter in logf_ nach Praefix, teure Suchlaeufe per g_dlog abgeschaltet).
- verbindung=steam: SteamNetworkingMessages (flache API aus steam_api64.dll, v002), Kanal 0, Flags 1|32.
  Host setzt Rich Presence connect="+coopmod_host <SteamID>"; Rueckrufe per SteamAPI_RegisterCallback:
  337 GameRichPresenceJoinRequested_t (Beitritt), 1251 SteamNetworkingMessagesSessionRequest_t (Host nimmt an).
  Start per Einladung: Befehlszeile enthaelt +coopmod_host <id>. steam_partner= als Notloesung (kleinere SteamID = Host).
  Einladen/Beitreten mit zwei Konten noch ungetestet.
- Paket: release/ (DLL md5 bcc242f9ce707820986b051676334c34, ini, install/uninstall).
