# op2serial32

DLL **SAE J2534-1 v04.04** (x86, 32 bits) pour le câble **Tactrix OpenPort 2.0**, qui passe par le
pilote CDC-ACM intégré à Windows (`usbser.sys`, port `COMx`) au lieu du pilote noyau Tactrix
(`openport.sys`).

Elle cible les machines où le pilote officiel ne se charge pas : Windows 11 **ARM64**
(Parallels sur Mac Apple Silicon, Surface, Snapdragon). Elle fonctionne aussi sur Windows x86/x64.
Rien à signer, aucun pilote à installer : Windows énumère déjà le câble comme « Périphérique série USB ».

Testée avec **FORScan 2.3.72**, qui la liste et l'ouvre sous le nom `OpenPort 2.0 serial (op2serial32)`.

## Matériel

| | |
|---|---|
| Câble | Tactrix OpenPort 2.0 (USB `0403:CC4D`, ou `0403:CC4C` avec carte microSD) |
| Firmware testé | `1.17.4877` |
| Windows | 11 ARM64 (x86 émulé). x86/x64 : même DLL |
| Protocoles | `CAN`, `ISO15765`, `ISO9141`, `ISO14230` (pas de J1850 : non câblé sur l'OP2.0) |

Le MS-CAN Ford (broches 3/11) n'est pas routé sur l'OP2.0 : il faut un adaptateur qui le ramène
sur 6/14, plus l'option FORScan « MS-CAN : Shared with HS ».

## Installation

1. Brancher le câble. Vérifier dans le Gestionnaire de périphériques : *Ports (COM et LPT)* →
   *Périphérique série USB (COMx)*. Le pilote Tactrix n'est pas nécessaire.
2. Décompresser `op2serial32-dist.zip`, puis lancer **`install.cmd` en administrateur**.
   - Copie dans `C:\Program Files (x86)\op2serial32\`.
   - Enregistrement sous `HKLM\SOFTWARE\WOW6432Node\PassThruSupport.04.04\OpenPort 2.0 serial (op2serial32)`.
3. Contrôle : `"C:\Program Files (x86)\op2serial32\j2534test.exe" --registry` doit finir sur `ALL OK`.
   `--stress 200` répète Open/Connect/Close pendant qu'un thread lit en boucle (test de concurrence ;
   émet un *tester present* CAN périodique, à lancer **hors véhicule**).
   Ce test n'envoie rien sur le bus.
4. FORScan → *Réglages* → *Connexion* : type **J2534 Pass-Thru**, adaptateur
   **OpenPort 2.0 serial (op2serial32)**. Décocher le **mode démo** dans *Réglages → Général*.

`uninstall.cmd` retire tout. Pour une installation manuelle, utiliser `op2serial32.reg`.

### Port COM

Le port est détecté par SetupAPI (VID/PID). Pour forcer un port : variable d'environnement
`OP2_COM=COM5`, ou nom de périphérique `COM5` passé à `PassThruOpen`.

## Journal

**Désactivé par défaut** : le journal contient tout le trafic en clair (VIN, échanges SecurityAccess).
Activation : `Logging=1` dans la clé de registre (commande affichée par `install.cmd`), ou variable
`OP2_J2534_LOG=<chemin>`. Chaque appel J2534 et chaque échange série sont alors consignés dans
`%LOCALAPPDATA%\op2serial32\op2serial32.log` (rotation au-delà de 32 Mo).
Les ReadMsgs vides répétés sont regroupés.

## Architecture

```
FORScan (x86) ──J2534──> op2serial32.dll ──CreateFile(\\.\COMx)──> usbser.sys ──USB CDC──> OpenPort 2.0
                           │
                           ├─ API thread : commandes "at… <seq>\r\n", attente de la réponse portant <seq>
                           ├─ reader thread : ReadFile overlapped → op2_stream (tokenizer) → réponses / trames
                           ├─ op2proto.c : parseur portable (testé sur hôte, ASan/UBSan)
                           └─ ticker thread : messages périodiques (planifiés dans la DLL, ~5 ms)
```

- Un canal par protocole (`ChannelID == ProtocolID`), 3 canaux simultanés (slots firmware).
- Réception ISO15765 multi-paquets : `START_OF_MESSAGE` / segments / fin, indications TX, loopback.
- Filtres : pass/block/flow-control (masque, motif, flow), 16 par canal, `atk` à l'arrêt.
- Ioctl : `GET/SET_CONFIG`, `READ_VBATT`, `READ_PROG_VOLTAGE`, `CLEAR_TX/RX_BUFFER`,
  `CLEAR_PERIODIC_MSGS`, `CLEAR_MSG_FILTERS`, `FAST_INIT`.
- Refusés : `SetProgrammingVoltage`, `FIVE_BAUD_INIT`, tables de messages fonctionnels.
- Conventions de retour Tactrix pour `ReadMsgs` : `ERR_TIMEOUT` si le délai expire avant d'avoir
  lu `NumMsgs` messages, `ERR_BUFFER_EMPTY` pour une lecture non bloquante vide.

### Protocole du câble (résumé)

- Commande : `at<c>[proto] args… <seq>\r\n` puis, pour `att`/`atf`/`aty`, le corps binaire.
  Réponse : `ar<c> … <seq>\r\n`. Erreur : `are <code J2534> <seq>`.
- Trame reçue : `ar<proto> <len> <type> <payload>` (CAN : horodatage 32 bits µs BE + ID 32 bits + données).

| Commande | Rôle |
|---|---|
| `ati` | version firmware (réponse `ari`, sans seq) |
| `ata` | ferme tous les canaux |
| `ato<p> <flags> <baud> <slot>` | ouvre un canal |
| `atc<p>` | ferme un canal |
| `att<p> <len> <txflags> <timeout µs>` + data | émission (accusée une fois sur le bus) |
| `atf<p> <type> <txflags> <len>` + masque/motif[/flow] | filtre → `arf<p> <id>` |
| `atk<p> <id>` | arrêt de filtre |
| `ats<p> <param> <val>` / `atg<p> <param>` | SET/GET_CONFIG |
| `atr 16` / `atr 17` | tension batterie / programmation (mV) |
| `aty<p> <len> 0` + data | FAST_INIT K-line |

## Compilation (macOS/Linux)

```sh
brew install mingw-w64          # i686-w64-mingw32-gcc
make                            # build/op2serial32.dll, build/j2534test.exe, tests hôte
make dist                       # build/op2serial32-dist.zip + SHA256SUMS.txt
```

`make test` compile le parseur pour l'hôte avec ASan/UBSan, sur des vecteurs repris de nc-flash
et de captures réelles du câble.

## Limites connues

- Messages périodiques émulés côté DLL (le format firmware n'est pas documenté). Précision environ 5 ms,
  suffisante pour un *tester present*.
- `ISO15765` : seuls les ID 11/29 bits standard ont été testés. Les adresses étendues
  (`ISO15765_ADDR_TYPE`) passent telles quelles au firmware.
- Une seule application à la fois peut ouvrir le port COM.
- Un hôte qui décharge la DLL (`FreeLibrary`) sans `PassThruClose` laisse fuir ses deux threads
  (ils gardent une référence au module) : pas de plantage, mais le port reste ouvert jusqu'à la fin du processus.

## Provenance et licences

Écrit à partir de deux implémentations libres, en complément de mesures faites sur le câble réel :

- [`libj2534_openport2`](https://github.com/roffe/libj2534_openport2) (Apache-2.0) :
  séquençage des commandes, `att` avec délai, slots multi-canaux, rétro-ingénierie du protocole USB.
- [`nc-flash-j2534`](https://github.com/cdufresne81/nc-flash-j2534) (BSD-3-Clause) :
  types d'enregistrements RX, assemblage ISO15765, `atk`/`aty`, vecteurs de tests du parseur.

Voir `NOTICE`. Projet sous licence Apache-2.0. Sans lien avec Tactrix ni FORScan.
OpenPort est une marque de Tactrix Inc.

## Réglage FORScan obligatoire (validé sur véhicule)

Réglages → Connexion → *J2534 specific* → **ISO15765 support** : 3ᵉ choix (CAN brut,
`ISO15765_J2534=2` dans `%APPDATA%\FORScan\settings.ini`). FORScan gère alors lui-même
l'ISO-TP sur le protocole CAN. En mode *Auto* (0) ou 1, FORScan utilise le protocole ISO15765
du câble : le PCM répond (`62 02 00 …` reçu) mais FORScan conclut « Unable to find PCM ».

Validé le 08/12/2026 sur Ford C-MAX 1.6 TDCi 2008 (HS-CAN) : VIN, modules PCM/ABS/EPS/IC,
lecture des DTC.
