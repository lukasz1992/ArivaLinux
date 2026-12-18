# alisocket

`alisocket` to klient testowy gniazd sterujących naszych demonów: `aliplayerd`, `diskd`, `networkd` i `pvrd`. Nie zna żadnych poleceń: wysyła linię i wypisuje odpowiedź. Służy do testów z powłoki.

To narzędzie diagnostyczne (`USERSPACE_DIAG` w `sdk.conf`). Build kładzie je do `dist/<board>/diag/alisocket`, a nie do obrazu. Do testów wgrywa się je do `/tmp` na pudełku. Aplikacja docelowa łączy się z gniazdami `/run/*.sock` sama.

## Użycie

```
alisocket GNIAZDO SŁOWO...     jedno polecenie: słowa złączone spacją
alisocket GNIAZDO [-]          każda linia ze stdin to osobne polecenie
```

`GNIAZDO` to ścieżka albo nazwa demona (z końcowym „d” albo bez):

| Nazwa | Gniazdo |
|---|---|
| `aliplayerd`, `aliplay` | `/run/aliplayerd.sock` |
| `diskd`, `disk` | `/run/diskd.sock` |
| `networkd`, `network` | `/run/networkd.sock` |
| `pvrd`, `pvr` | `/run/pvrd.sock` |

Przykłady:

```
alisocket diskd info sda1
alisocket aliplayerd open /mnt/sda1/ts/film.ts vpid=auto apid=auto
printf 'status\nlist\n' | alisocket networkd
alisocket pvrd events            # zdarzenia, aż do Ctrl-C
```

## Protokół (wspólny dla wszystkich demonów)

- Polecenie to jedna linia tekstu: `SŁOWO [ARG...]`, zakończona `\n`.
- Odpowiedź to zero lub więcej linii danych `+ ...`, a na końcu dokładnie jedna linia `ok ...` albo `err ...`.
- `ok stream ...` zostawia połączenie otwarte. Potem przychodzą linie `event ...`, a `alisocket` wypisuje je do Ctrl-C.
- Zdarzenia mogą przyjść między liniami odpowiedzi. Klient, który nie czyta, zostaje rozłączony, więc nigdy nie blokuje demona.

`alisocket` czeka na linię `ok`/`err` najwyżej 30 s. Inny limit ustawia `ALISOCKET_TIMEOUT=sekundy`, a 0 oznacza brak limitu.

Kody wyjścia:

| Kod | Znaczenie |
|---|---|
| 0 | wszystkie odpowiedzi `ok` |
| 1 | była odpowiedź `err` |
| 2 | błędne użycie |
| 3 | brak demona albo zerwane połączenie |
| 4 | brak odpowiedzi w limicie czasu |

## aliplayerd: odtwarzanie (`/run/aliplayerd.sock`)

| Polecenie | Działanie |
|---|---|
| `open ŚCIEŻKA [vpid=P] [apid=P] [audio=pcm\|raw]` | otwiera plik `.ts`; `play` zaczyna odtwarzanie. `vpid`/`apid`: `0` (domyślnie) – brak strumienia, `auto` – pierwszy strumień wideo / audio z PMT, albo numer PID (dziesiętnie lub `0x…`). Trzeba podać przynajmniej jeden: samo `vpid` – bez dźwięku, samo `apid` – bez obrazu |
| `live 0 [vpid=P] [apid=P] [audio=pcm\|raw]` | strumień z tunera 0 (`audio=raw`: AC-3 i DTS bez dekodowania do odbiornika HDMI jako IEC 61937; DTS tylko tak się gra)  (dostrojonego przez inny program); PID-y jak w `open` – bez nich odmowa. `play` zaczyna odtwarzanie; pauza niedostępna |
| `play` | zaczyna odtwarzanie otwartego pliku; po `pause` wznawia od miejsca zatrzymania (`ok play (resumed)`) |
| `pause` | wstrzymuje: obraz zostaje na ostatniej klatce, dźwięk zatrzymuje się razem z nim (`state=paused`); `play` wznawia, `stop` kończy |
| `stop` | zatrzymuje i zamyka źródło |
| `status` | stan: `state=idle\|open\|playing\|paused\|stopping` i `file=` |
| `mute [on\|off]` | wycisza dźwięk albo go przywraca (przełącznik karty dźwiękowej; zostaje po zmianie źródła i `stop`); bez argumentu: stan. Odpowiedź: `ok mute on\|off` |
| `volume [N\|+[N]\|-[N]]` | głośność 0..100: `N` ustawia, `+` podgłaśnia, `-` ścisza (domyślnie o 5, w granicach 0..100); bez argumentu: bieżący poziom. Odpowiedź: `ok volume N` |
| `info` | ostatnie dane o źródle: `+ info video ...`, `+ info audio ...`, `+ info kernel ...`; `ok info (none)`, gdy nic nie gra |

Zdarzenia dostaje każdy podłączony klient. Nie trzeba ich zamawiać.

| Zdarzenie | Kiedy |
|---|---|
| `event end ŚCIEŻKA rc=N [err TEKST]` | źródło się skończyło (`rc=0`: do końca albo po `stop`) |
| `event info video codec= w= h= fps= scan= aspect= ...` | format obrazu, przy pierwszym nagłówku i przy każdej zmianie |
| `event info audio codec= rate= ch= kbps= lang= ...` | format dźwięku |
| `event info kernel frames= frame_bytes= pool_bytes= ...` | zasoby dekodera przydzielone dla źródła |

Pełna lista kluczy jest w `userspace/aliplay/daemon/proto.h`.

## diskd: dyski i pendrive'y (`/run/diskd.sock`)

`DEV` to nazwa urządzenia (`sda1` albo `/dev/sda1`). `MP` to ścieżka montowania, a `-` oznacza domyślną.

| Polecenie | Działanie |
|---|---|
| `help` | lista poleceń |
| `list` | wszystkie urządzenia, po jednej linii `+ dev=...` |
| `info [DEV]` | to samo dla jednego urządzenia (dla dysku z partycjami: jego partycje) |
| `mount DEV [MP\|-] [OPCJE]` | montuje; tylko do odczytu, chyba że podano `rw`. Opcje: `ro rw noatime nodiratime sync`. Bez `MP`: `/mnt/ETYKIETA` albo `/mnt/NAZWA` |
| `unmount DEV\|MP [force]` | `sync` i odmontowanie; `force` najpierw zatrzymuje procesy, które używają punktu montowania |
| `readwrite DEV\|MP` | przemontowuje do zapisu |
| `readonly DEV\|MP` | `sync` i przemontowanie tylko do odczytu; gdy są pliki otwarte do zapisu: `err busy` |
| `benchmark DEV\|MP` | zapis i odczyt 16 MiB (`O_DIRECT`, bloki 64 KiB); wymaga montowania do zapisu. Odpowiedź: `ok write_mbps=N read_mbps=N` |
| `sleep DEV` | usypia dysk obrotowy (SCSI STOP UNIT); dla flash: `err not rotational` |
| `wake DEV` | budzi dysk (START UNIT) |
| `events` | `ok stream events`, potem zdarzenia |

Linia urządzenia ma postać:

```
dev=sda1 disk=sda size_bytes=N fs=vfat label= uuid= type=rotating|flash|unknown state=clean|dirty|unknown
mounted=yes|no mountpoint=... ro=0|1 vendor= model= removable=0|1
```

Polecenia zmieniające stan (`mount`, `unmount`, `readwrite`, `readonly`, `benchmark`, `sleep`, `wake`) wykonują się po jednym naraz. Drugie takie polecenie w tym czasie dostaje `err busy`.

Zdarzenia (po `events`):

| Zdarzenie | Kiedy |
|---|---|
| `event add dev=...` | nowe urządzenie jest gotowe; dalej pełna linia urządzenia |
| `event remove dev=...` | urządzenie zniknęło |
| `event mount dev= mountpoint= fs= ro=` | montowanie zrobione przez `diskd` (także automount) |
| `event remount dev= mountpoint= ro=` | zakończone `readwrite` albo `readonly` |
| `event unmount dev= mountpoint=` | odmontowanie, także po wyjęciu urządzenia |

## networkd: sieć (`/run/networkd.sock`)

Zmiany są tylko w RAM. Restart `networkd` wczytuje ustawienia z odbiornika na nowo.

| Polecenie | Działanie |
|---|---|
| `status` | `+ iface= state= mode=`, `+ eth0=` (kabel), dla Wi-Fi `+ ssid= bssid= chan= security= mfp= rssi=` (`security=open\|wpa2-psk\|wpa3-sae\|owe`, `mfp=1`: ramki zarządzające chronione, `mfp=0`: nie), `+ ip= mask= gw= dns= lease_left=` |
| `scan` | widoczne sieci Wi-Fi: `+ bssid= chan= freq= rssi= sec= saved= ssid="..."`; `sec=open\|wpa2-psk\|wpa3-sae\|wpa3-transition` (SAE i WPA2-PSK)`\|owe\|other`; sieci WPA3 i OWE są rozpoznawane także w kompilacji bez `WPA3=1` (nie da się wtedy z nimi połączyć) |
| `list` | zapisane sieci: `+ index= sec= usable= ssid="..."` (bez haseł) |
| `connect [N\|SSID]` | od teraz łączy tylko z zapisaną siecią N (1..3) albo o danym SSID; bez argumentu: z dowolną |
| `reconnect` | zrywa połączenie i zaczyna od nowa; kończy też `disconnect` |
| `disconnect` | zrywa połączenie i zostaje wyłączony (`state=off`) do `connect` albo `reconnect` |
| `dhcp` | adres z DHCP |
| `static IP MASKA BRAMA DNS [DNS2]` | adres stały; `BRAMA 0.0.0.0` oznacza brak trasy domyślnej |
| `iface auto\|eth0\|wlan0` | wybór interfejsu (`auto`: eth0, gdy jest kabel, w przeciwnym razie wlan0) |
| `events [on\|off]` | zdarzenia na tym połączeniu |
| `help` | lista poleceń |

SSID są w cudzysłowie. Znaki spoza ASCII mają postać `\xHH`.

Zdarzenia: `event iface NAZWA|none`, `event link up|down`, `event state STAN`, `event wifi connected "SSID"`, `event wifi disconnected`, `event ip A.B.C.D|none`.

## pvrd: nagrywanie (`/run/pvrd.sock`)

Liczby można podać dziesiętnie albo jako `0x...`.

| Polecenie | Działanie |
|---|---|
| `record PLIK PID[,PID...] [cache=KB] [limit=N[s\|K\|M\|G]] [pmt=PID]` | zaczyna nagrywanie (jedno naraz) do nowego pliku, który nie może istnieć. PAT, PMT i PCR `pvrd` dodaje sam. `cache` od 256 do 8192 KB, domyślnie 6144. `limit=Ns` kończy po N sekundach, `limit=N[K\|M\|G]` po N bajtach |
| `stop` | kończy nagrywanie: zapisuje cache, robi `fdatasync`, zamyka plik. Odpowiedź: `ok stop bytes= sec= drops=` |
| `status` | `+ state=idle\|recording\|stopping\|error`, `file=`, `bytes_written=`, `cache_kb_used=`, `drops=`, `cc_errors=`, `bitrate_kbps=`, `disk_write_kbps=`, `pids=`, `sec=`, `mem_avail_kb=` ... |
| `add_pid PID`, `del_pid PID` | zmienia PID-y trwającego nagrania (PAT, PMT i PCR nie da się usunąć) |
| `events [on\|off]` | zdarzenia na tym połączeniu |
| `help` | lista poleceń |

Zdarzenia:

| Zdarzenie | Kiedy |
|---|---|
| `event record_started PLIK` | nagrywanie się zaczęło |
| `event record_stopped PLIK bytes= sec= drops= reason=stop\|limit\|eof\|error` | nagrywanie się skończyło |
| `event cache level=PROCENT` | cache przekroczył 50, 75 albo 90% |
| `event disk_slow write_kbps= in_kbps=` | dysk nie nadąża za strumieniem |
| `event mem_low avail_kb= cache_kb=` | mało pamięci; limit cache jest obniżony |
| `event error TEKST` | błąd zapisu, przepełnienie dvr0, PID nienagrywany, brak pamięci ... |

Szczegóły wszystkich protokołów są w plikach `proto.h` każdego demona.
