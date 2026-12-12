<p align="center"><img src="docs/logo.webp" alt="NitroView – gyors képnéző macOS-re, Windowsra és Linuxra" width="800"></p>

# jpeg-nitro

[English](README.md) | **Magyar**

A **NitroView** nagyon gyors képnéző **macOS-re, Windowsra és Linuxra**. Fotókat, szkenneléseket,
Photoshop-fájlokat, nyers (raw) képeket, vektoros rajzokat, PDF-eket és betűtípus-fájlokat nyit meg, és saját dekóderekre épül,
amelyek minden képet több CPU-magon dekódolnak: egy 24 megapixeles JPEG egy asztali Intel
processzoron kb. 11 ms alatt nyílik meg, tízszer gyorsabban, mint a rendszer dekóderével, így egy
fotósorozat olyan gyorsan lapozható, ahogy a billentyűt nyomod. A vektoros
rajzok bármekkora nagyításban élesek.

Felhasználói felülete gyakorlatilag nincs: egy ablak a képpel, lapozni és nagyítani billentyűkkel
és az egérrel lehet.

| platform | néző |
|---|---|
| macOS 12-től, Intel és Apple Silicon | `nitroview.app` (Cocoa + Metal, universal) |
| Windows 10-től, Direct3D 11-gyel | `nitroview.exe` (egyetlen önálló fájl) |
| Linux, GNOME | `nitroview-gnome` (GTK 4 + libadwaita), Flatpakként is |
| SDL3 + OpenGL (Linuxon és macOS-en kipróbálva, x86 és ARM) | `nitroview-sdl` (egyetlen önálló fájl) |

Mind a négy ugyanúgy viselkedik: ugyanazok a billentyűk, egér- és érintőpados gesztusok, nagyítás
és ablakkezelés, teljes képernyő, diavetítés és előtöltés. Az eltéréseket a
[Platformok](#platformok) rész sorolja fel.

## Letöltés és telepítés

Kész buildek a GitHubon: [Releases](https://github.com/gereoffy/jpeg-nitro/releases).

**macOS:** nyisd meg a dmg-t, és húzd a `nitroview.app`-ot az Applications mappába. A dmg
hitelesített (notarized), ezért Gatekeeper-figyelmeztetés nélkül nyílik. Hogy ez legyen az
alapértelmezett képnéző: a Finderben egy képen Információ → Megnyitás ezzel → nitroview → Az
összes módosítása. Képeket vagy mappát a Dock-ikonra vagy az ablakra is rá lehet húzni, vagy az O-val, ⌘O-val
megnyitni; a futó néző átveszi az új fájlokat.

**Windows:** csomagold ki a `nitroview-windows-x64.zip`-et bárhová, telepíteni nem kell semmit. A
`nitroview.exe --register` felajánlja az összes képtípushoz az Intézőben (az aktuális felhasználónak,
rendszergazdai jog nélkül), és megnyitja a Beállítások → Alapértelmezett alkalmazások oldalt, ahol ki
kell választani (az alapértelmezést a Windowsban csak a felhasználó választhatja); a `--unregister`
visszavonja. Ha fut, a megnyitott fájlok a futó ablakban jelennek meg (`-n`: új ablakban). A
`_noavx2` zip az AVX2 nélküli processzorokhoz való (AMD FX, 2013 előtti Intel). A HEIC-fotókhoz a
Microsoft „HEVC Video Extensions” bővítménye kell a Store-ból.

**Linux, GNOME:** `flatpak install --user nitroview-gnome.flatpak`. A HEIC-fotókhoz az
`org.freedesktop.Platform.codecs-extra` kiterjesztés kell a Flathubról.

**Linux SDL3-mal:** csomagold ki a `nitroview-linux-x64.tar.gz`-t (vagy az `-arm64`-et Asahi
Linuxon Apple M1 / M2-n és Raspberry Pi 4 / 5-ön): egyetlen fájl bármilyen asztalhoz, Waylandre és
X11-re, amihez csak a glibc 2.35 vagy újabb kell. A `nitroview-sdl --register` az aktuális
felhasználónak felveszi az asztal alkalmazásai közé („Megnyitás ezzel” a fájlkezelőben), az
`--unregister` eltávolítja. Ez a néző HEIC-fájlokat nem nyit meg (lásd [HEIC](#heic)).

Fordítás saját kezűleg, a make-opciók és a dekóderek használata saját programból:
[BUILDING.md](BUILDING.md) (angolul).

## Használat

```
nitroview [-f] [-s ms] [-j n] kep.jpg ... | konyvtar/
```

Adj neki fájlokat, egy mappát vagy egyetlen fájlt: ez utóbbinál a lapozás a mappája többi képén halad
végig, a fájlkezelő sorrendjében (a mappát csak az első lapozáskor olvassa be, így a macOS csak akkor
kér hozzáférési engedélyt a mappához, ha tényleg lapozol). A `-f` teljes képernyőn indít, a `-s ms`
diavetítést, a `-j n` a dekódolás és a rajzolás szálainak számát korlátozza. Paraméterek nélkül (vagy `-h`-val) a
program kiírja az összes kapcsolót; a windowsos és az SDL-es néző fájl nélkül indítva
fájlválasztó ablakot nyit.

### Billentyűk

| billentyű | funkció |
|---|---|
| PgDn / Space | következő kép |
| PgUp / Backspace | előző kép |
| Home / End | első / utolsó kép |
| [ / ] | többoldalas rajz (CDR, Visio, DXF / DWG, draw.io, PDF, DjVu, egy betűtípus glyphjei) előző / következő oldala (címsor: [page 2/5]); többképes DICOM-fájl előző / következő képe (címsor: [frame 2/40]; a kép sorszáma lapozáskor megmarad) |
| + / − | nagyítás / kicsinyítés (√2-es lépések, pontosan megáll 100%-nál és az illesztett méretnél) |
| 0 | illesztés a képernyőhöz: a kis képeket is felnagyítja (lapozáskor is megmarad, a W-ig) |
| 1 | eredeti méret: egy képpixel = egy képernyőpixel |
| 2 … 8 | 200% … 800%, pixelpontosan: egy képpixel = N×N képernyőpixel |
| ← → ↑ ↓ | a nagyított kép mozgatása (Shifttel fél képernyőnyi lépés) |
| W | vissza a kép saját méretére (kis képek 100%-on), az ablak újra követi a képek méretét |
| R / Shift + R | a kép elforgatása a képernyőn 90°-kal jobbra / balra (ha a fotó tájolása hiányzik vagy hibás); a fájl nem változik |
| E / Shift + E | DNG, RW2, régebbi ARW, DICOM: 1/3 EV-vel világosabb / sötétebb (±3 EV-ig); vektoros rajzok: háttérszín váltása; DjVu: a felnagyított szöveg éleinek simítása (ki / sima / simább); lapozáskor megmarad |
| Del (Macen ⌘ + Backspace is) | törlés: a fájl a mellette lévő (rejtett) `.delete` mappába kerül, jön a következő kép; semmi nem vész el |
| U / Ctrl + Z (Macen ⌘ Z) | az utolsó törlés visszavonása: a fájl visszakerül a helyére |
| F / F11 | teljes képernyő be/ki |
| P | diavetítés szüneteltetése / folytatása |
| Esc / Q | kilépés (Esc teljes képernyőn: vissza ablakba) |

### Egér és érintőpad

| gesztus | funkció |
|---|---|
| húzás | a nagyított kép mozgatása |
| görgő | nagyítás a kurzor alatti pont körül (kattanásonként √2-es lépés; érintőpadon folyamatos, csippentés is) |
| dupla kattintás | illesztett → 100% a kattintott ponton; újra → vissza illesztettre |
| jobb kattintás / Shift + jobb kattintás | következő / előző kép |
| Ctrl + görgő | előző / következő kép (érintőpadon 40 képpontonként egy kép) |
| egér oldalgombok (vissza / előre) | előző / következő kép |

### Az ablak és a nagyítás

- Az ablak a kép méretét veszi fel: pontosan 100%-on, ha elfér a képernyőn, különben a kép
  oldalarányával akkorára, amekkora elfér (fekete sávok nélkül). Nagyításkor az ablak a képpel együtt
  nő a képernyő méretéig, kicsinyítéskor visszazsugorodik; a 0 visszaállítja.
- Lapozáskor az ablak követi az egyes képek méretét, a közepét megtartva. Ha az ablakot magad
  méretezed át (szélhúzás, zöld gomb, ablakrendezés), megtartja azt a méretet; a W visszaállítja a
  kép méretére, és újra bekapcsolja az automatikus méretezést.
- **A nagyítás és a pozíció lapozáskor megmarad**: egy sorozatban ránagyíthatsz egy részletre (mondjuk
  a szemekre), és végiglapozva megkeresheted a legélesebb képet. Nagyítás közben az ablak, a nagyítás
  és a pozíció változatlan marad.
- Az egész számú nagyítások (200%, 300%, 400%, …, a görgővel vagy a +/− gombokkal elérve is) a
  képpontokat pontos négyzetekként mutatják; a többi szint simán interpolált.
- A görgős nagyítás a kurzor alatti pontot helyben tartja; amíg a kép valamelyik irányban keskenyebb
  az ablaknál, abban az irányban középen marad, amíg ki nem tölti az ablakot.
- A címsor mutatja a fájlnevet, a méretet, a nagyítást és a dekódolási időt. Az EXIF-orientációt
  figyelembe veszi. A lapozás az első és az utolsó képnél megáll.

### Diavetítés

`-s <ms>` (vagy `--slideshow <ms>`): a következő kép akkor jön, amikor az aktuális már `ms`
ezredmásodperce a képernyőn van (`-s 2000` klasszikus diavetítés, `-s 40` ~25 kép/s). Ha egy kép
betöltése tovább tart, kivárja, így egy kép sem marad ki. Az utolsó képnél megáll; a P szünetelteti;
a lapozó gombok közben is működnek, és onnan folytatja. Az időzítés a monitor frissítéséhez igazodik
(60 Hz-en ±8 ms).

### Tippek

- Ha Macen a Ctrl + görgő az egész képernyőt nagyítja, a macOS Kisegítő lehetőségek nagyítása van a
  Ctrl + görgetés gesztusra állítva (Rendszerbeállítások → Kisegítő lehetőségek → Nagyítás). Ha a
  csippentés nem csinál semmit, a gesztus ki van kapcsolva (Rendszerbeállítások → Trackpad → Görgetés
  és nagyítás → Nagyítás vagy kicsinyítés).
- A nagyító billentyűk karakter szerint működnek, így bármilyen kiosztáson és a numerikus
  billentyűzeten is mennek.
- A törlés csak a mellette lévő rejtett `.delete` mappába teszi a fájlt; az U visszavonja, a mappa
  pedig bármikor kézzel üríthető (vagy visszaállítható).

### Platformok

| | macOS | Windows | GNOME | SDL (Linux) |
|---|---|---|---|---|
| fájlok / mappa megnyitása | O vagy ⌘O, ráhúzás az ikonra vagy az ablakra | O / Shift + O, ráhúzás | Megnyitás-ablak, ráhúzás | O / Shift + O |
| alapértelmezett néző | Finder: Az összes módosítása | `--register` | a Flatpak, vagy `make gnome-register` | `--register` |
| HEIC | igen (VideoToolbox) | a HEVC Video Extensions bővítménnyel | a codecs-extra kiterjesztéssel | nem |
| színkezelés | az ICC-profilokat figyelembe veszi | sRGB | sRGB | sRGB |
| nem saját formátumok | Apple ImageIO | WIC | a GTK betöltői | stb_image (csak GIF, BMP, interlaced PNG, sérült / CMYK JPEG) |
| ablak | követi a képet | követi a képet | lapozáskor megtartja a méretét (Wayland), a 0 maximalizálja | követi a képet |

A GNOME-os néző Czirok Ferenc munkája. A windowsos érintőpados gesztusok nincsenek kipróbálva.

## Támogatott formátumok

| formátum | mit nyit meg | korlátok |
|---|---|---|
| **JPEG** | baseline és progresszív, bármilyen chroma-mintavételezés, szürkeárnyalatos | CMYK, aritmetikai kódolás, sérült vagy csonka fájlok |
| **PNG** | minden nem interlaced PNG: 8 / 16 bites, palettás, 1 / 2 / 4 bites, átlátszósági kulcs, alfa (fekete háttéren) | interlaced PNG (ritka) |
| **HEIC** | iPhone-fotók (8 bites 4:2:0 HEVC, a csempézettek is), a rendszer HEVC-dekóderével: lásd [HEIC](#heic) | |
| **AVIF** | 8 / 10 / 12 bit, 4:2:0 / 4:2:2 / 4:4:4 / szürke, alfa, rácsok, vágás / forgatás / tükrözés (az AV1-et a [dav1d](https://code.videolan.org/videolan/dav1d) bontja ki) | a réteges csempékből álló rácsot (két Apple-tesztfájl) nem dekódolja |
| **WebP** | veszteséges (VP8) | veszteségmentes és átlátszó WebP |
| **TIFF** | tömörítetlen, PackBits, LZW, Deflate, CCITT G3 / G4; 1–16 bites szürke, palettás, RGB, CMYK, alfa; csíkok vagy csempék, chunky vagy planar | JPEG-tömörítésű TIFF |
| **JPEG 2000** (JP2, J2K, JPH) | 1. rész: veszteségmentes (5/3) és veszteséges (9/7), csempék, rétegek, bármelyik feldolgozási sorrend, 1–16 bit, szürke / RGB / sYCC, paletta, alfa; HTJ2K (15. rész) | CMYK, a 2. rész kiterjesztései (JPX), a több HT-készletes kódblokkú HTJ2K, PPM / PPT; a GPU textúrakorlátjánál nagyobb kép fél / negyed méretben nyílik meg |
| **JPEG XL** (JXL) | veszteséges és veszteségmentes, 8–16 bites egész és lebegőpontos (HDR), szürke / RGB, alfa, ICC-profil, veszteségmentesen átkódolt JPEG, csempézett és rétegzett kép, progresszív fájl; Lightroom-export | a patch-et, spline-t, felskálázást, LF-képkockát vagy keverő réteget használó fájl nem nyílik meg (a libjxl kódoló néhány beállítása); a filmszemcse-zaj kimarad; animációból csak az első kép; a HDR SDR-re leképezve |
| **PSD / PSB** | 8 bites RGB és szürkeárnyalatos fájlok összefésült (kompozit) képe, mind a négy tömörítéssel; az összefésült átlátszóság fekete háttéren | más színmódok és bitmélységek; a „Maximize Compatibility” nélkül mentett fájlok |
| **fényképezőgépes raw** (DNG, RW2, ARW, CR2, NEF, NRW, RAF) | a nyers adatból teljes felbontásban előhívva: DNG, Panasonic RW2 és a régebbi Sony ARW fájlok; a gép teljes méretű JPEG-je, amit a fájlba tett: CR2, NEF, NRW, RAF és az újabb Sony ARW fájlok (a fájlnak csak ez a része olvasódik be) | előhívásnál nincs zajszűrés és objektívkorrekció; a GPU textúrakorlátjánál nagyobb kép fél méretben nyílik meg; Sony A100 / A300 / A350: csak a kis JPEG-jük |
| **DICOM** (orvosi képek) | tömörítetlen, RLE, JPEG (8 és 12 bites), veszteségmentes JPEG, JPEG 2000, HTJ2K és JPEG XL; 1–32 bites szürke, palettás, RGB / YBR | JPEG-LS, színes 12 bites veszteséges JPEG, videó, deflate-tel tömörített fájl; a rárajzolt rétegek (overlay) nem jelennek meg |
| **PCX** (PC Paintbrush, DOS) | fekete-fehér, CGA 4, EGA 16 és VGA 256 színes, 24 bites RGB; a csonka fájl is, ameddig tart | |
| **SVG**, SVGZ | alakzatok, útvonalak, színátmenetek, vágás, maszk, minta, `<style>` stíluslap, szöveg a rendszer betűtípusaival, beágyazott képek; a csak szimbólumokból álló sprite a szimbólumai áttekintő lapjaként | a szűrők kimaradnak (árnyék, elmosás); a HTML nem jelenik meg |
| **CorelDRAW** (CDR 5 – X6, CMX) | rajzok, szöveg (hiányzó font helyett hasonlóval), beágyazott bitképek, többoldalas dokumentumok; a megjelenített terület a rajz befoglaló kerete, nem a lap | a mintakitöltések nincsenek elforgatva vagy ferdítve |
| **Visio** (VSD / VSDX; stencilek és sablonok) | alakzatok, szöveg, beágyazott képek, többoldalas dokumentumok | a sraffozott kitöltések még kimaradnak; a szövegmezők a tárolt értéküket mutatják |
| **draw.io** (.drawio, .dio) | alakzatok, összekötők úgy vezetve, ahogy a draw.io vezeti őket, feliratok részleges HTML- és matematika-támogatással, többoldalas diagramok | a hiányzó vagy külső stencilek és képek helyén a nevük látszik; részletek: [DRAWIO.md](DRAWIO.md) |
| **OpenStreetMap** (.osm, .osm.gz) | térkép-exportok: területhasználat, víz, épületek, utak, határok, utca- és helynevek (nagyítva olvashatók) | nincsenek érdekes pontok (POI) és tömegközlekedés; a .osm.pbf nem nyílik meg |
| **WMF / EMF** (Windows-metafájlok), WMZ / EMZ | a GDI-rajz, szöveg a rendszer betűtípusaival, DIB bitképek a maszkjaikkal, színátmenetes kitöltés, vágás, világtranszformációk | az EMF+ rekordok (GDI+ rajzok) kimaradnak; a másoláson és a maszkpárokon kívüli raszterműveletek közelítőek |
| **DXF**, **DWG** (R13 – R2018, az R2007 nem) | a modelltér és a lapok a nézetablakaikkal, külön oldalanként; DWG: lásd [DWG](#dwg) | a multileaderek, a multiline-ok, a 3D testek, a csatolt képek, a külső hivatkozások (xref) és az AutoCAD Architecture / Mechanical saját elemei nem jelennek meg; a vonalvastagság nem számít; bináris DXF nem nyílik meg |
| **PDF** | oldalak, beágyazott betűtípusok, minden színátmenet-, keverési és maszktípus, csempézett minták, képek, CMYK-színek úgy, ahogy az Acrobat mutatja, ICC-profilok, megjegyzések; [pdfparse3](https://github.com/gereoffy/pdfparse3) | a JPX PPM/PPT nem támogatott; a keverés RGB-ben történik, CMYK-csoportokban is; jelszó nem támogatott |
| **Adobe Illustrator** | a 9-es és későbbi verziók: PDF-ként; az 1–8-as verziók (PostScript): görbék, színek, színátmenetek, minták, képek, szöveg; ezek EPS-fájljai is | a többi EPS-fájl (általános PostScript) nem nyílik meg; a csatolt (linked) elemek nem látszanak |
| **DjVu** | a dokumentum oldalai minden rétegükkel: színes szöveg és a háttérkép | a JPEG-kódolású rétegeket (ritka) nem dekódolja; nincs rejtett szöveg, tartalomjegyzék, megjegyzés; a külön fájlokból álló (indirect) dokumentumok |
| **Betűtípusok** | TTF, OTF, TTC / OTC, WOFF, WOFF2, EOT, Type 1 PFB / PFA, SVG-betűtípusok; az összes glyph rácsa a betűtípus sorrendjében; az SVG-glyphek (emojik) a következő lapokon | a tömörített EOT és a bitképes betűtípusok nem nyílnak meg; COLR; változó betűtípusnak az alappéldánya látszik; nincs alávágás / ligatúra |
| **minden más** (GIF, BMP, …) | az operációs rendszer dekóderével (ImageIO, WIC, a GTK betöltői; az SDL-es nézőben az stb_image) | a fenti korlátokba ütköző fájlok is |

A vektoros rajzokat először egészben rajzolja ki, így a lapozás, az illesztés és a kicsinyítés
ugyanúgy megy, mint a fotóknál. Ennél jobban felnagyítva a látható részt képernyő-felbontásban újra
kirajzolja, amint a nagyítás vagy a pozíció egy pillanatra megáll, így a csippentés folyamatos marad,
és a kép a megállás után élesedik ki.

### HEIC

A HEIC-fotók HEVC (H.265) képek, a HEVC-re pedig licencet igénylő szabadalmak vonatkoznak: az
operációs rendszerek dekóderei ezzel együtt jönnek, a saját megvalósításunk nem. Ezért az általunk
terjesztett binárisok a HEIC-et csak a rendszer dekóderével bontják ki: macOS-en a VideoToolbox-szal
(a nitroheic párhuzamosan adja át neki egy iPhone-fotó csempéit), Windowson a WIC-kel (a Microsoft
HEVC Video Extensions bővítményének telepítve kell lennie), a GNOME-os nézőben a GTK betöltőivel (a
Flatpaknak a codecs-extra kiterjesztés kell); az SDL-es néző ilyenkor egyáltalán nem mutat
HEIC-fájlokat. A saját HEVC-dekóderünk, a nitrohevc (csak intra, a H.265 szabvány alapján írva; a
deblocking és az SAO szűrő kimarad, fotókon ez nem látszik) csak a saját kezűleg, `make NITROHEVC=1`-gyel
fordított buildben van benne ([BUILDING.md](BUILDING.md#macos)), saját használatra: a szabadalmak
kérdése ekkor a tiéd.

### DWG

A DWG-rajzokat saját olvasó, a nitrodwg nyitja meg: az objektumokat úgy olvassa, ahogy az ACadSharp
(C#, MIT), az Open Design Alliance formátumleírásával ellenőrizve, és úgy adja át a nitrodxf-nek,
ahogy ugyanennek a rajznak a DXF-je tenné. A LibreDWG-t nem használjuk (GPL); a `dwg2dxf`-je a
teszteléskor referencia volt. 8341 rajzból 4848 pixelre azonos; a többi többnyire ott tér el, ahol a
LibreDWG elveszít valamit: minden névtelen blokkot ugyanúgy nevez el (a méretezések és a régi
sraffozások ilyenkor mind ugyanazt az egy blokkot mutatják), egy blokkot és a beszúrásait máshogy
nevez el, elhagyja a polyline-ok szélességét, az ékezetes betűket és egyes színeket, a true color
színeket pedig úgy írja ki, hogy egy DXF-olvasó rosszul értelmezi. Az R2007-es és az R12-es vagy
régebbi rajzok nem nyílnak meg (ezeket DXF-be kell konvertálni).

Fehér háttéren a DXF- és DWG-rajzok színei egy ötöddel sötétebbek (a fehérből világosszürke lesz),
így a világos vonalak is látszanak; az előtérszín (fehér háttéren fekete) nem változik. Az azonos
tartalmú lapok csak egyszer szerepelnek.

### Sérült fájlok

Ha valamelyik saját dekóder hibát észlel (érvénytelen Huffman-kód, idő előtt véget érő adat, rossz
számú restart marker, …), feladja, és a néző a rendszer dekóderére vált, ami megmutatja, ami
menthető (például egy félig letöltött fájl felső részét). Ha semmi nem tudja dekódolni (ismeretlen
formátum, sérült fejléc, üres fájl), a címsorban `CANNOT DECODE` áll, és a lapozás megy tovább.

A JPEG 2000 és a JPEG XL dekóder maga mutatja meg, amit ki tud olvasni, a címsorban `[damaged]` áll.
Egy csonka vagy sérült JPEG 2000 fájlban minden csempe a sérülés előtt beolvasott csomagokat tartja
meg: egy rétegzett fájl elmosódottabb lesz, egy el nem ért csempe szürke. JPEG XL-ben egy sérült vagy
hiányzó 256×256-os csoport csak az elmosódott 1:8-as képét mutatja (veszteségmentes képnél a terület
üres); ha az egész keret által igényelt rész hiányzik, az egész kép elmosódott. A sérült fő fejléc
továbbra is hiba, orvosi képet (DICOM) pedig sérülten sosem mutat.

### Színkezelés

macOS-en a beágyazott ICC-profilokat minden formátumnál figyelembe veszi (Display P3 az iPhone-okról
és a Mac-es képernyőképekből, Adobe RGB a szkennelésekből, …); a profil nélküli képeket sRGB-nek
tekinti, és széles színtartományú kijelzőn a széles színtartomány is megmarad. A windowsos, a
GNOME-os és az SDL-es néző minden képet sRGB-ként mutat (a profilt figyelmen kívül hagyja).

## Miért gyors

Minden formátumot a saját dekóderünk bont ki, amely egyetlen képet is több CPU-magon dekódol, még
az eredendően soros tömörítésű formátumoknál is: a JPEG és a DNG Huffman-folyamát és a PNG
deflate-folyamát spekulatívan, párhuzamos darabokban fejti vissza. Az inverz DCT Intelen AVX2-t,
ARM-on NEON-t használ, a színkonverzió és a skálázás a GPU-n fut, és a néző a következő képeket
előre dekódolja, amíg az aktuálisat nézed.

| formátum | tesztkép | libnitro | referencia-dekóder |
|---|---|---|---|
| JPEG | 24 MP-es fotó | **11 ms** | libjpeg-turbo 107 ms (1 szálon) |
| progresszív JPEG | 24 MP-es fotó | **79 ms** | libjpeg-turbo 336 ms |
| PNG | 38 valódi PNG, átlag | **43 ms** | ImageIO 318 ms, Wuffs 171 ms |
| PSD | 24 MP, RLE | **5 ms** | ImageIO 170 ms |
| HEIC | 12 MP-es iPhone-fotó | **33 ms** | ImageIO 200 ms |
| DNG | 20 MP-es raw | **8 ms** | ImageIO 210–510 ms |
| WebP | 42 MP | **100 ms** | ImageIO 360 ms |
| TIFF | 13 MP-es 16 bites szken (73 MB) | **2 ms** | ImageIO 31 ms |
| AVIF | 41 webes AVIF, átlag | **10 ms** | ImageIO 32 ms |
| SVG | 38 MB-os rajz | **0,53 s** | WebKit 1,4 s, CoreSVG 2,4 s |
| CorelDRAW | 17,7 MB-os, csak vektoros terv | **1,8 s** | libcdr `cdr2xhtml` 5,4 s (csak SVG-vé alakítás) |
| DXF | 7,5 MB-os alaprajz | **17 ms** | ezdxf 8,7 s |
| DWG | 1 MB-os alaprajz | **20 ms** | |
| Visio | 15 MB, 6 oldal, képekkel | **87 ms** | |
| PDF | nagy CAD-tervek, átlag | **119 ms** | macOS (a Preview renderelője) 170 ms |

Asztali Intel i9-en mérve. Egy 2020-as M1-es MacBook Airen egy 24 MP-es JPEG ~30 ms alatt
dekódolódik, háromszor gyorsabban, mint ugyanazon a gépen az Apple hardveres JPEG-dekódere. Egy
mappányi 24 MP-es fotó a kijelző frissítési sebességével, 60 kép/s-mal játszható le, így egy timelapse
teljes felbontásban, valós időben nézhető. Hogy az egyes dekóderek hogyan csinálják, és az összes
mérés: [BENCHMARKING.md](BENCHMARKING.md) (angolul).

## Fordítás és a könyvtár

[BUILDING.md](BUILDING.md) (angolul): a nézők fordítása minden platformon, a make-opciók, és a
`libnitro`, a dekóderek egyetlen könyvtárként a saját programodhoz (egy százsoros példaprogrammal,
amely bármilyen általa dekódolt képet BMP-vé alakít), és `libnitrovec`, a vektoros rajzok ugyanígy
(a `nitrodraw` példaprogrammal: bármely rajz egy oldala BMP-vé). [FILES.md](FILES.md) (angolul): melyik forrásfájl mi.

## Licenc

MIT, lásd [LICENSE](LICENSE), a mástól átvett kóddal és az opcionális függőségek licenceivel együtt.
Ez a szoftver részben az Independent JPEG Group munkáján alapul.
