# PulseLooper 2 — TODO / Revue de code

Synthèse de la revue effectuée avec `ollamaquery2.py -c` (`/agentic plan`,
`/agentic thinking`, modèle `qwen4-35b-a3b-ud-q4_k_m`) — rapport complet :
`/tmp/opencode/ollama_analysis.txt`.

## Priorité 1 — Concurrence / thread-safety (critique)

- [x] **Protéger `audioPool_`** (`looper_engine.hpp/.cpp`).
  - `mixTracks()` fait `audioPool_.find()` sur le thread audio.
  - L'UI fait `erase`/insert via `clearBuffer()`, `pasteBuffer()`,
    `setBufferAudio()`, `clearAudio()` (`loadSession`) sans verrou.
  - `finalizeRecording()` peut écrire dedans depuis le thread UI via
    `toggleRecord()`.
  - `App::persistPendingRecording()` lit `bufferAudio(id)` pendant que le
    thread audio peut finaliser.
  - Cible : file de commandes lock-free SPSC UI→audio + partage audio via
    `std::shared_ptr<const std::vector<float>>` (ou double-buffer atomique).

- [x] **Protéger les champs `LoopBuffer`** écrits par deux threads.
  - Thread audio (`mixTracks`, `applyDownbeatTransitions`) : `offsetMs`,
    `playheadRatio`, `peak`, `state`.
  - Thread UI (`buffer_list.cpp`, `togglePlay`, `switchPattern`,
    `clearBuffer`, `pasteBuffer`) : `muted`, `soloed`, `volume`,
    `lengthBeats`, `offsetTargetMs`, `state`.
  - Cible : mutations UI via file de commandes ; champs exposés au thread
    audio en atomiques ou publiés en fin de bloc.

- [x] **Remplacer/limiter `recordMutex_`** (`std::recursive_mutex`).
  - Pris par `processInput()`, `process()`, `toggleRecord()`,
    `recordingProgress()` → blocages possibles du thread audio.
  - `toggleRecord()` → `finalizeRecording()` → `debugLog()` sous ce mutex.
  - Cible : structure lock-free (voir point 1) ; à défaut `try_lock` +
    différé côté audio.

- [x] **Sortir les I/O et allocations du thread audio**.
  - `startRecording()` / `finalizeRecording()` appellent `debugLog()`
    (mutex + `std::string` + write/flush fichier) depuis le callback audio.
  - `generateMetronome()` appelé depuis `mixMetronome()` dans le callback
    quand BPM/signature changent (`std::vector::assign`, `sin`/`exp`).
  - Cible : `debugLog` → file tamponnée vidée par l'UI ; métronome
    pré-généré/rebuild différé via flag atomique.

- [x] **Atomiciser les ids/état de capture**.
  - `armedBufferId_`, `recordingBufferId_` : lus sans verrou dans `process()`
    et écrits par l'UI (`clearBuffer`, `toggleRecord`).
  - `inputChannels_`, `inputLeftChannel_`, `inputRightChannel_` : écrits par
    l'UI (`setInputLayout`, `setCaptureChannelPair`,
    `openCaptureWithBackend`) et lus dans `captureInput()`/`updateInputMeter()`
    (risque de lecture hors bornes si le nombre de canaux change).

- [x] **`TempoClock` : compositions atomiques non atomiques**.
  - `advance()` (thread audio) vs `setExactBeat`/`syncBeatTo`/`reset`/`setBpm`
    (thread MIDI / UI). Pas d'UB mais updates perdues / micro-sauts de phase.
  - Cible : seqlock ou commandes appliquées côté thread audio.

- [x] **`RtAudioBackend::stopStream` async Pulse** : s'assurer que le
  `LooperEngine` survit aux derniers callbacks du thread détaché à la
  fermeture (risque use-after-free exit-time).

## Priorité 2 — Latence audio

- [x] **Auto-calibration de latence** : `latencyCompMs` (défaut 60 ms) et
  `clockCompMs` sont 100 % manuels. Lire la latence réelle du stream
  (RtAudio `getStreamLatency()`/`streamTime`, PipeWire `PW_KEY_NODE_LATENCY`)
  pour initialiser/configurer par device.
- [x] **Démarrage d'enregistrement pas sample-accurate** : `startRecording()`
  s'exécute dans le thread de sortie au downbeat, mais le thread de capture
  ne voit `recordingBufferId_` qu'à la frontière de bloc suivante (jusqu'à
  256 frames ≈ 5,8 ms) ; `captureInput()` inclut aussi les échantillons
  avant le downbeat dans le bloc courant.
- [x] **Master MIDI non échantillonnique** : `MidiSync::masterLoop()` boucle
  `sleep_for(1ms)` avec rattrapage max 4 ticks → gigue ms, décorrélé de
  l'horloge audio. Cible : ticks 24 PPQN dérivés de `globalFrames()` dans le
  callback audio (compteur atomique).
- [x] Micro-optimisations : éviter `std::fmod` + double par échantillon dans
  `mixTracks` (phase incrémentale float), éviter de re-zero la sortie dans
  `process()` (déjà faite par le backend), éviter `getmaxyx` par caractère
  dans `drawVolumeBar()`.

## Priorité 3 — Robustesse / gestion d'erreurs

- [x] `LooperEngine::exportMixWav` : borner `bars` (nombre de mesures) et
  capturer `std::bad_alloc` (sinon `bars=100000` → crash).
- [x] Écritures atomiques : `session.json` et `~/.pulselooper2` via
  `*.tmp` + `rename` (actuellement `std::ios::trunc` en place).
- [x] `App::loadSession` / `LooperEngine::setPatterns({})` : le `setPatterns`
  vide est un no-op → les anciens patterns restent en cas de chargement
  partiel ; ajouter un vrai `resetPatterns()`, valider `lengthBeats > 0`,
  `volume`, `offset_ms`.
- [x] `RtAudioBackend::openStream` / `PipeWireAppBackend` :
  `actualSampleRate`/`actualBufferFrames` reflètent la valeur demandée, pas
  la valeur négociée ; `--tone` (main.cpp) incrémente la phase avec 44100
  codé en dur ; README workspace peut afficher un sample rate faux.
- [x] `PipeWireAppBackend::onProcess` : utiliser les channels réellement
  négociés plutôt que `config.inputChannels`.
- [x] Fichiers `/tmp` à noms fixes (`/tmp/pulselooper.debug.log`,
  `/tmp/pulselooper.stderr.log`, workspace par défaut `/tmp/pulselooper2`) :
  collisions multi-utilisateurs / symlinks — à documenter ou sécuriser.

## Priorité 4 — Petits bugs ciblés

- [x] `RtMidiBackend::openInputPort` : assigner `impl_->callback` **avant**
  `openPort()` (course avec le thread callback RtMidi).
- [x] `CardsViewWidget::handleKey` : clamper `selected_` avant
  `devices_[selected_]` (la liste peut rétrécir après `refreshDevices()`).
- [x] `RtAudioBackend::name()` retourne toujours `"rtaudio"`, même pour
  `rtaudio:alsa`/`rtaudio:pulse` (cosmétique).
- [x] `App::refreshDevices()` toutes les 2 s ouvre un `PipeWireAppBackend`
  + `pw_context_connect` + énumération complète sur le thread UI →
  micro-freezes UI ; envisager un cache/thread dédié.

## Priorité 5 — Nettoyage / dette

- [x] Supprimer le code mort : `App::logKey` (déclaré non défini),
  `kClickBufferId` inutilisé, `lastStreamConfig_.inputChannels =
  engineConfig.inputChannels` (no-op), champs inutiles `lastSentTickTime_`.
- [x] Encapsuler `LooperEngine::audioPool()` : l'exposer en lecture seule
  (`const&` seulement) + accesseurs mutateurs contrôlés.
- [x] Nommer les constantes magiques : decay meters `0.90f`/`0.85f`,
  seuil dérive MIDI `0.25` beats, gain `0.2`, `latencyCompMs = 60`.
- [x] `draw.cpp::marquee()` utilise `std::time(nullptr)` → animation 1 Hz
  saccadée ; utiliser une horloge monotone.
- [x] Corriger le commentaire `ignoreTypes(true, false, false)` dans
  `rtmidi_backend.cpp` (active sensing n'est pas ignoré).

## Priorité 6 — Tests / outillage

- [x] Ajouter un run **TSAN** du selftest avec faux backends alimentés
  depuis un vrai thread (reproduirait la course `audioPool_`).
- [x] Cible `make test-asan`.
- [x] Retirer les chemins en dur `/tmp/opencode/...` du selftest.
- [x] Ajouter des tests pour `exportMixWav` (bornes), `saveSessionMetadata`,
  `writeRawBuffer`, reprise après signal.

## État d'avancement

Tous les points ci-dessus ont été traités :

- Thread-safety : file SPSC UI→audio (`src/core/spsc_queue.hpp`), clips
  `shared_ptr<const AudioClip>` + événements audio→UI, métadonnées
  `LoopBuffer` atomiques + seqlock structurel, suppression de
  `recordMutex_`, buffer de pré-roll timestampé pour la capture, timers MIDI
  dérivés de `TempoClock::midiTicks()`, garde `detachCallback()` sur les
  backends (arrêt Pulse asynchrone sûr).
- Realtime : plus de `debugLog`/I/O/allocation/mutex dans le callback audio ;
  métronome pré-généré côté UI et transféré par commande ; buffers de
  recording préalloués à l'armement ; phase incrémentale sans `fmod` par
  échantillon ; `process()` n'efface plus la sortie (contrat backend).
- Latence : `inputLatencyMs()`/`outputLatencyMs()` exposés par les backends
  (RtAudio + PipeWire `pw_time`), auto-calibration configurable
  (`latency_comp_auto`, `clock_comp_auto`), démarrage d'enregistrement
  échantillon-aligné via timestamp downbeat + ring de pré-roll.
- Robustesse : bornes + capture `bad_alloc` sur l'export WAV, écritures
  atomiques (tmp+rename) pour session/raw/config, `resetPatterns()`,
  validation des champs au chargement, taux/buffer/canaux réellement
  négociés, logs `/tmp` ouverts en `O_NOFOLLOW` mode 0600 et documentés.
- Bugs ciblés / nettoyage : ordre callback RtMidi, clamp `CardsViewWidget`,
  nom `rtAudio:<api>`, énumération des devices (PipeWire app inclus) sur un
  thread de fond, code mort supprimé, `audioPool()` en lecture seule,
  constantes nommées, marquee sur horloge monotone.
- Tests : `make test` (étendu : bornes export, écritures atomiques,
  validation session, finalisation partielle, capture séparée, concurrence
  audio/UI), `make test-tsan` et `make test-asan` ; plus de chemins
  `/tmp/opencode` en dur dans le selftest.

Note : pour PulseAudio via RtAudio, `getStreamLatency()` retourne 0 dans le
backend `pa_simple` ; l'auto-calibration utilise alors une période de buffer
comme borne basse (la compensation reste ajustable manuellement dans les
options).

---

## Deuxième revue externe — après refonte thread-safety / temps réel

Source : `~/bin/ollamaquery2.py -c` dans `pulselooper2`, `/agentic plan`,
`/reasoning low`, modèle `nemochonk-nano-95b-a7b-ud-q4_k_xl`, 28 étapes.
Rapport complet : `/tmp/opencode/ollama_analysis6.txt`.

Verdict de l'IA : la refonte traite une grande partie du TODO précédent, mais
plusieurs problèmes concrets restent, dont 3 P0 et plusieurs P1.

### P0 — mémoire / capture

- [x] **Débordement de `inputChannelPeaks_`**
  (`src/core/looper_engine.cpp:updateInputMeter`) :
  - `left`/`right` sont désormais bornés à `min(kMaxMeterChannels, channels) - 1`
    dans le meter, la capture et `setCaptureChannelPair()`.
  - `setInputLayout()`, `openStream()` et `openCaptureWithBackend()` clampent
    aussi la paire avec `clampCapturePair()` (validé par
    `testMeterBoundsAndChannelPairClamp`).

- [x] **Canaux / taux PipeWire renégociés après l'ouverture**
  (`src/backend/pipewire_app_backend.cpp:Impl::onParamChanged/onProcess` +
  `src/core/looper_engine.cpp:openCaptureWithBackend/processInputAudio`) :
  - Le backend publie le format exact du buffer en cours
    (`callbackChannels`/`callbackRate`) avant d'appeler le callback moteur et
    borne le chunk au `dmaxsize` disponible.
  - Le wrapper de capture moteur relit `inputChannelCount()`/`sampleRate()` à
    chaque callback, met à jour la paire/le stride et mémorise
    `captureSampleRate_` pour l'alignement temporel ; tout changement est
    journalisé (`engine.captureFormat`). Testé par
    `testCaptureChannelRenegotiation`.

- [x] **UAF / corruption au réarmement pendant une finalisation différée**
  (`src/core/looper_engine.cpp:toggleRecord/startRecordingAudio/tryFinalizeRecordingAudio`) :
  - `startRecordingAudio()` refuse de démarrer (et laisse le buffer `Armed`)
    tant que `recordingBufferId() >= 0`, `finalizeRequested_`,
    `recordingClip_` ou `captureInProgress_` indiquent qu'un enregistrement
    précédent n'est pas totalement finalisé.
  - Le démarrage est retenté au downbeat suivant ; test concurrent
    capture/audio/UI (`testConcurrentAudioUiAndCapture`) sous TSAN/ASAN.

### P1 — concurrence, horloge, temps réel, persistance

- [x] **Transitions quantifiées pas alignées sur le downbeat**
  (`src/core/looper_engine.cpp:process/applyDownbeatTransitionsAudio`) :
  - `process()` segmente le mixage à chaque `frameOffset` de downbeat
    (`TempoClock::Events::crossings`), applique `applyDownbeatTransitionsAudio()`
    exactement à cette frontière et reconstruit le snapshot par segment.
  - Validé par `testQuantizedTransitionExactOffset` (silence avant l'offset,
    lecture après l'offset).

- [x] **Data race structurelle sur les patterns**
  (`src/core/looper_engine.cpp:movePattern/mixTracks/applyDownbeatTransitionsAudio`) :
  - `movePattern()` n'échange plus les objets `Pattern`/`std::vector` : il
    permute les métadonnées et les `LoopBuffer` en place par opérations
    atomiques, sans jamais invalider les adresses du layout fixe 16 × 32 lues
    par le callback audio.
  - `movePattern()` ajouté aux tests concurrents TSAN/ASAN.

- [x] **Incohérences de `TempoClock` entre threads et downbeats perdus**
  (`src/core/tempo_clock.cpp:advance/reset/setExactBeat/syncBeatTo`) :
  - Toutes les mises à jour de phase et les champs dérivés (`absoluteBeat`,
    `currentBeat`, `midiTicks`, `lastTotalBeats`, `lastDownbeatBeat`,
    `globalFrames`) sont réalisées atomiquement sous un petit verrou atomique
    commun à `advance`/`reset`/`setExactBeat`/`syncBeatTo`.
  - `Events::crossings` rapporte tous les beats/downbeats croisés dans un
    bloc (jusqu'à 32) avec leur offset ; le dernier downbeat est conservé.
  - Validé par `testClockMultipleDownbeatsAndCoherence` et le test concurrent
    sous TSAN.

- [x] **Violations temps réel dans le callback audio**
  (`src/core/looper_engine.cpp:buildTrackSnapshot/drainCommandsAudio/retireVoid`) :
  - `buildTrackSnapshot()` fait au plus 8 tentatives sans `yield` puis réutilise
    le dernier snapshot cohérent mis en cache.
  - `drainCommandsAudio()` traite au plus 32 commandes par callback et applique
    une backpressure si la file de clips retirés est presque pleine.
  - Les clips retirés passent par une file SPSC dédiée (`retiredQueue_`, 1024
    entrées) avec débordement audio borné, libéré uniquement côté UI ;
    `retireVoid()` ne détruit plus de `shared_ptr` dans le callback.

- [x] **Files pleines et persistance incomplète**
  (`src/core/looper_engine.cpp:pushCommand/toggleRecord/tryFinalizeRecordingAudio/audioPool`
  + `src/ui/app.cpp:persistPendingRecording`) :
  - `toggleRecord()` publie la commande `ArmRecording` avant de marquer le
    buffer `Armed` et renvoie `None` si la file est pleine (plus d'armed
    fantôme) ; `clearBuffer`/`pasteBuffer`/`setBufferAudio`/
    `removeBufferAudio`/`clearAudioPool`/`finalizeActiveRecording` gèrent
    aussi les échecs (rollback miroir UI ou retry).
  - Les clips finalisés ont une file dédiée (`finalizedEvents_`, 128 entrées +
    débordement) et `takeFinalizedBufferIds()` retourne tous les ids finalisés
    depuis le dernier tour UI ; `drainAudioEvents()`/`audioPool()`/
    `saveSession()` restent donc cohérents même si `events_` (logs) est plein.
  - `App::persistPendingRecording()` suit un ensemble de buffers sales, écrit
    chaque RAW indépendamment, réessaie après échec (throttle 250 ms) et ne
    sauvegarde les métadonnées qu'après succès des RAW.
  - Tests : `testCommandQueueFullNoGhostArmed`, `testMultipleFinalizationsDrained`.

### P2 — alignement de la capture séparée

- [x] **Alignement temporel approximatif entre streams indépendants**
  (`src/core/looper_engine.cpp:processInputAudio/startRecordingAudio`) :
  - L'alignement utilise les timestamps `steady_now()` partagés + le taux de
    capture réellement négocié (`captureSampleRate_`).
  - Si le downbeat souhaité est plus ancien que le pré-roll, le clamp n'est
    plus silencieux : `capturePrerollUnderrun_` est positionné, le dépassement
    est journalisé (`prerollUnderrun=1` dans `engine.finalizeRecording`) et
    exposé via `LooperEngine::capturePrerollUnderrun()`. Le sous-échantillonnage
    du ring en cours de copie est détecté de la même façon.
  - Testé par `testCapturePrerollUnderrunFlag`.

### Couverture de tests relevée par l'IA

- [x] `tests/selftest.cpp:testConcurrentAudioUi` couvre maintenant aussi la
  capture concurrente, `movePattern()`, la saturation de la file de commandes
  et la cohérence de l'horloge ; les nouveaux tests unitaires couvrent le
  meter borné, les transitions à l'offset exact, les downbeats multiples, les
  finalisations multiples drainées et la renégociation de canaux/taux
  (plus le débordement du pré-roll).
- [x] `Makefile:test-tsan` / `test-asan` compilent et instrumentent les
  backends (`src/backend/*.cpp`) en plus du core.

### Validation

- `make` : OK
- `make test` : `selftest: all checks passed`
- `make test-tsan` : `selftest: all checks passed`
- `make test-asan` : `selftest: all checks passed`
- Test TUI réel `rtaudio:pulse` : enregistrement complet auto-sauvegardé
  (`prerollUnderrun=0`) et `SIGINT` en cours de capture → finalisation
  partielle + `session.json`/`buffer_01.raw` + sortie propre code 0.

---

## Troisième revue externe — après correction de la deuxième revue

Source : `~/bin/ollamaquery2.py -c` dans `pulselooper2`, `/agentic plan`,
`/reasoning low`, modèle `qwen4-35b-a3b-ud-q4_k_m`, 21 étapes.
Rapport complet : `/tmp/opencode/ollama_analysis7.txt`.

Verdict de l'IA : les 3 P0 et les 5 P1 de la deuxième revue sont bien corrigés
dans le code (bornes meter, renégociation PipeWire, garde réarmement,
transitions au `frameOffset`, stabilité des `LoopBuffer`, `TempoClock` et
downbeats multiples, budget/backpressure RT, files finalisées dédiées,
persistance/retry, détection du sous-parcours pré-roll). Il reste toutefois
une data race réelle et plusieurs points de robustesse.

### P1 — data race réelle

- [ ] **Champs de log de format capture non atomiques**
  (`src/core/looper_engine.hpp` + `src/core/looper_engine.cpp:process` /
  `openCaptureWithBackend`) :
  - `lastLoggedCaptureChannels_` et `lastLoggedCaptureRate_` sont de simples
    `unsigned int`.
  - Ils sont lus/écrits par le thread audio dans `process()` (bloc
    `engine.captureFormat`) et remis à zéro par le thread UI dans
    `openCaptureWithBackend()`.
  - Cas déclenchable : `App::openCaptureOnly()` réouvre la capture pendant que
    le stream de sortie tourne.
  - Conséquence : data race (UB, détectable TSAN) même si l'effet visible est
    seulement un log manqué ou dupliqué.
  - Piste : les passer en `std::atomic<unsigned int>`.

### P2 — robustesse / cohérence

- [ ] **`retireVoid()` : libération potentielle en RT et `emergencyRetired_`
  jamais drainé** (`src/core/looper_engine.cpp:retireVoid` /
  `flushAudioOverflow`) :
  - `emergencyRetired_` (128 slots) n'est vidé nulle part et ne se libère
    qu'au destructeur du moteur : fuite bornée en cas de stall UI prolongé.
  - Si `retiredQueue_` (1024) + `retiredOverflow_` (256) + les slots
    d'urgence sont tous pleins, le `shared_ptr` local se détruit dans le
    thread audio (libération d'un gros vecteur en RT).
  - Chemin pathologique, mais la promesse « aucune libération de clip dans le
    callback » n'est pas tenue à la marge.
  - Piste : drainer les slots d'urgence dans `flushAudioOverflow()`, puis
    garantir une dernière ressource non libératrice (ou marquer/abandonner
    explicitement plutôt que détruire en RT).

- [ ] **`TempoClock::syncBeatTo()` ne resynchronise pas `lastTotalBeats_`**
  (`src/core/tempo_clock.cpp:syncBeatTo`) :
  - Modifie `exactBeat_` sans mettre à jour `lastTotalBeats_`.
  - Un drift ≤ 0.25 beat corrigé par `syncBeatTo` peut laisser une
    incohérence transitoire entre `lastTotalBeats_` et la phase, provoquant
    un micro-saut de quantification/downbeat en mode slave MIDI.
  - Piste : après `publishBeatDerived(next)`, faire
    `lastTotalBeats_.store(floor(next))` comme `setExactBeat()`.

- [ ] **`persistPendingRecording()` sauvegarde les métadonnées malgré un RAW
  en échec** (`src/ui/app.cpp:persistPendingRecording`) :
  - Si `writeRawBuffer()` échoue pour un buffer, l'id reste dans
    `dirtyRawBuffers_` (retry OK), mais un autre buffer réussi met
    `metadataDirty_` à vrai et déclenche `saveSessionMetadata()`.
  - `session.json` peut alors décrire un état `PLAYING` sans fichier
    `buffer_XX.raw` écrit (au rechargement le buffer repasse `EMPTY`).
  - Piste : ne sauvegarder les métadonnées que lorsque tous les RAW sales ont
    réussi (ou différer jusqu'au succès complet).

- [ ] **Taux capture ≠ taux sortie : `targetFrames` calculé sur le mauvais
  taux** (`src/core/looper_engine.cpp:toggleRecord` / `processInputAudio`) :
  - `targetFrames` est calculé avec `clock().sampleRate()` (sortie) mais
    `processInputAudio()` écrit `captureSampleRate_` frames/seconde.
  - En multi-device avec des taux différents, la durée enregistrée dérive du
    ratio des taux et `recordingProgress()` est fausse.
  - Piste : rééchantillonner vers le taux de sortie, ou au minimum rejeter /
    signaler explicitement un enregistrement dont le taux de capture diffère
    du taux de sortie.

### P3 — cas limites / hygiène

- [ ] **`pasteBuffer()` sur un buffer en cours d'enregistrement**
  (`src/core/looper_engine.cpp:pasteBuffer` / `tryFinalizeRecordingAudio`) :
  - `pasteBuffer()` pousse `StopRecording(discard=true)` puis applique l'état
    collé (`Stopped`), mais la branche `discard` de `tryFinalizeRecordingAudio()`
    écrit ensuite `BufferState::Empty`, écrasant l'état collé.
  - Piste : ne forcer `Empty` que si l'état courant est encore
    `Recording`/`Armed`, préserver `Stopped`.

- [ ] **`finalizeActiveRecording()` mutateur d'état RT depuis l'UI**
  (`src/core/looper_engine.cpp:finalizeActiveRecording`) :
  - Quand `!running`, écrit `finalizeRequested_`/`finalizeDiscard_` (champs
    possédés par le thread audio) et appelle `tryFinalizeRecordingAudio()`
    directement depuis l'UI.
  - Sûr aujourd'hui (appelé stream arrêté), mais invariant non vérifié ;
    fragile si un futur appel se produit stream actif.
  - Piste : documenter/assert l'invariant « stream non running » ou passer
    systématiquement par une commande/synchronisation.

- [ ] **Divers P3** :
  - Dead code `EngineEvent::Type::FinalizedClip` / `Retired` (remplacés par
    les files dédiées `finalizedEvents_` / `retiredQueue_`).
  - `src/main.cpp:playTone()` : `actualRate` pris après `openStream` ; les
    premiers callbacks gardent un fallback 44100 si le taux négocié diffère.
  - `App::openAudio()` énumère encore les devices synchronement sur le thread
    UI (`refreshDevices()` → `collectDevicesLocked()` → PipeWire).
  - `writeWorkspaceReadme()` non atomique (contrairement à session/raw/config).
  - `TempoClock::lockState()` : spin sans yield ; risque théorique
    d'inversion de priorité si l'UI/MIDI est préempté en section critique.
  - Pas de test automatisé de reprise après signal (uniquement smoke TUI
    manuel).

---

## Correctifs retour matériel Analog Rytm (USB MIDI)

- [x] **`clock_comp_ms` / `frames_per_buffer` écrasés au lancement**
  (`src/core/config.cpp`, `src/ui/app.cpp`) :
  - `clock_comp_ms` était remplacé par la valeur auto (un buffer = 5.333 ms à
    256 frames/48 kHz) à chaque ouverture de flux, même après édition manuelle
    du JSON. Les valeurs manuelles sont désormais détectées via
    `clock_comp_auto_value_ms` / `latency_comp_auto_value_ms` (+ migration des
    anciens fichiers sans version) et respectées.
  - `frames_per_buffer` était borné à 256 minimum ; plage supportée 64–4096
    avec pas puissances de deux dans le menu options (128/64 accessibles).
  - Les changements d'options sont sauvegardés immédiatement (plus seulement
    à la sortie propre).
  - `mixMetronome()` applique la compensation avec le bon signe : positif
    avance le clic de la latence de sortie, sans clamp/stutter au démarrage.

- [x] **Jitter MIDI clock master (BPM détecté 117–122.3 sur Analog Rytm)**
  (`src/core/midi_sync.cpp:masterLoop`) :
  - L'ancien thread envoyait les clocks en dépilant `TempoClock::midiTicks()`
    toutes les 500 µs : ticks quantifiés aux frontières de blocs audio
    (5.33 ms) et doubles ticks périodiques lors du rattrapage.
  - Les clocks sont maintenant planifiées sur des échéances absolues
    `steady_clock` à la période exacte `60/(bpm*24)`, sans rafale de rattrapage.
  - Validation : `tests/selftest.cpp:testMidiSync` mesure les timestamps réels
    d'envoi (58 ticks : moyenne 20.834 ms, maxDev 0.058 ms en `make test`,
    0.11 ms en ASAN) et un moniteur RtMidi/ALSA externe sur le port loopback
    `Midi Through` mesure 96 ticks à 120.00 BPM (min 119.56 / max 120.33 BPM,
    maxDev 0.077 ms).

- [x] **MIDI slave : Stop non verrouillé** (`src/core/midi_sync.cpp`) :
  - Après `0xFC`, les octets `0xF8` résiduels/continus ne redémarrent plus le
    transport, l'estimation BPM ni le click ; seuls `Start`/`Continue`
    réactivent. `Continue` reprend la position courante sans reset, `Start`
    revient à 0. Testé par `testMidiSync` (clocks ignorées après Stop,
    tolérance premier clock si master déjà lancé, `Continue`/`Start`).

- [x] **BPM flottant à deux décimales** (`src/ui/app.cpp`,
  `src/ui/widgets/transport_bar.cpp`) :
  - Affichage `%.2f` (ex. `120.00`), `+/-` par pas de 1.00, `,`/`.` par pas de
    0.01 hors F4, `B` pour saisir une valeur exacte (virgule ou point accepté),
    arrondi au centième ; sauvegarde/chargement session en double vérifié avec
    `128.25`.

- [x] **CLICK/clock row : réglage direct de la compensation**
  (`src/ui/widgets/buffer_list.cpp`, `src/ui/app.cpp`) :
  - La ligne CLICK affiche l'état réel `AUTO/MAN ±xxx.x ms` (au lieu du
    placeholder `+00ms`).
  - `<`/`>` et `,`/`.` ajustent `clock_comp_ms` par pas de 1 ms, passent en
    manuel, affichent un status et sauvegardent immédiatement la config ;
    `h/l`/`m` conservent volume/mute du métronome.

- [x] **BPM slave stabilisé / playback des pistes non modulé par le jitter**
  (`src/core/midi_sync.cpp`) :
  - L'ancien `smoothedBpm_` (moyenne exponentielle par tick, mise à jour à
    chaque horloge) modifiait `clock().bpm()` ~48 fois/s : le ratio de
    lecture `currentBpm / recordedBpm` des pistes variait en continu
    (accélération/décélération + artefacts de resampling), et le métronome
    était régénéré en boucle UI.
  - Le BPM slave est maintenant estimé par régression linéaire sur une
    fenêtre glissante de 49 timestamps (~1 s à 120 BPM), arrondi au centième,
    avec deadband 0.10 BPM et au moins 0.5 s entre deux changements. Les
    micro-variations (<0.10 BPM) ne touchent plus le BPM du transport ni le
    ratio de lecture des pistes.
  - Test ajouté dans `testMidiSync` : 55 clocks à 120 BPM avec gigue ±1.2 ms
    → BPM final proche de 120 et ≤ 6 changements de BPM (au lieu de ~chaque
    tick auparavant).

- [x] **MIDI slave : sauts de phase résiduels (distorsion persistante)**
  (`src/core/tempo_clock.cpp/.hpp`, `src/core/midi_sync.cpp`,
  `src/core/looper_engine.cpp`) :
  - Après le correctif d'interpolation cubique, il restait une distorsion
    audible due aux appels `syncBeatTo()` à chaque tick : `exactBeat` était
    décalé de force (saut de position des pistes jusqu'à ~0.5 ms par tick,
    soit ~48 Hz) pour rattraper la latence de rendu/quantification des
    callbacks audio, ce qui modulait la phase et produisait des raies
    spectrales massives (pureté spectrale mesurée ≈ -27.6 dB contre -139 dB
    hors sync sur un sinus 5 kHz).
  - Nouveau verrouillage de phase **sans saut** : `TempoClock` expose un
    `trimBpm_` atomique (`effectiveBpm()`) utilisé par `advance()`,
    `mixTracks()` et l'enregistrement, sans changer le BPM de base affiché ni
    régénérer le métronome. `MidiSync` filtre l'erreur de phase (EMA τ=2 s) et
    pilote un trim borné à ±0.5 BPM (Kp=20) ; `exactBeat` n'est resynchronisé
    que sur désynchro majeure (>0.25 beat). `syncBeatTo` n'est plus appelé par
    le slave.
  - Test ajouté : gigue de callbacks ±220 frames/tick → aucun saut de phase
    (`ΔexactBeat` = pas nominal à <5e-4 beat près), trim borné.
  - Simulation 5 kHz en lofi avec clocks MIDI gigue ±0.8 ms : saut maximal de
    dérivée seconde 0.207 (identique au sinus pur), contre 0.995 avant.

- [x] **Distorsion harmonique en MIDI slave (ratio ~119.98/120)** 
  (`src/core/looper_engine.cpp:mixTracks`) :
  - Cause : en mode `lofi`, la lecture utilisait un nearest-neighbour ; dès
    que `currentBpm / recordedBpm` n'était pas exactement 1 (ex. 119.98/120),
    l'index fractionnaire glissait et répétait/sautait des échantillons,
    produisant une distorsion large bande (≈ -8.5 dB d'erreur relative à
    5 kHz contre -47 dB en cubique) indépendante du volume.
  - Correctif : interpolation cubique Hermite 4 points pour le mode `smooth`,
    et automatiquement en mode `lofi` lorsque `|ratio - 1| <= 1%` (couvre
    les micro-écarts du slave MIDI) ; le nearest reste réservé aux
    transpositions volontaires importantes en `lofi`.
  - Test : `testResamplingQualityNearUnity` (sine 5 kHz, ratio 119.98/120,
    lofi) vérifie une erreur relative < 2 % (cubique ≈ 0.4 % ; nearest ≈ 37 %
    échouerait).


- [x] **Sync MIDI avec les applications locales** (`src/core/midi_sync.cpp/.hpp`,
  `src/ui/app.cpp`) :
  - Le menu `M` liste déjà tous les ports ALSA (matériel + applis) ; ajout de
    deux entrées `[VIRTUAL]` :
    - `Master -> [VIRTUAL] PulseLooper Clock Out` : port virtuel ALSA
      (`PulseLooper:PulseLooper Clock Out`) diffusant Start/Stop/Clock à tous
      les abonnés (plusieurs applis et/ou matériel simultanément via
      `aconnect`/`qpwgraph`).
    - `Slave <- [VIRTUAL] PulseLooper Clock In` : port virtuel d'entrée
      (`PulseLooper:PulseLooper Clock In`) recevant la sync de toute
      application connectée.
  - `startMasterVirtual()` / `startSlaveVirtual()` dans `MidiSync`, sélection
    et statut dans le menu, tests `FakeMidiBackend` (port virtuel créé,
    Start/Clock/Stop émis, entrée virtuelle traitée).
  - Validation réelle RtMidi/ALSA : un second client RtMidi abonné à
    `PulseLooper Clock Out` reçoit 38 clocks à 20.832 ms (min 20.775 / max
    20.849 ms) ; un client externe envoyant Start/Clock/Stop sur
    `PulseLooper Clock In` pilote bien le transport (playing, BPM 119.98,
    beat 1.167) puis le stoppe.

- [x] **Backend PipeWire natif complet + sélection persistante**
  (`src/backend/pipewire_backend.cpp/.hpp`, `backend_factory.cpp`,
  `main.cpp`, `ui/app.cpp`, `core/config.cpp/.hpp`, `core/looper_engine.cpp`) :
  - Remplacement de `pipewire-app` par un backend natif unique `pipewire`
    (alias `pipewire-app` conservé en mode « applications seulement ») :
    - sortie `Audio/Sink`, entrée `Audio/Source`, monitors de sinks
      (`<sink> (monitor)`), flux applicatifs `Stream/Output/Audio` (`[APP]`)
      dans une seule liste de devices ;
    - `pw_stream` avec `PW_STREAM_FLAG_RT_PROCESS`, `PW_KEY_NODE_LATENCY`
      issu de `frames_per_buffer`, `target.object` par nom de nœud,
      `stream.capture.sink=true` pour les monitors ;
    - suppression de l'ancien `PipeWireAppBackend` et de sa duplication de
      liste dans `App::collectDevicesLocked()`.
  - Sélection de paires de canaux en entrée **et** en sortie :
    - sortie multicanale : flux pleine largeur du device + scatter temps
      réel de la paire stéréo dans `outputFirstChannel` (préalloué, chunké,
      zéro allocation dans le callback) ;
    - entrée : capture pleine largeur + `inputPack` temps réel pour les
      demandes de sous-ensemble (`inputFirstChannel` / paire de secours) ;
    - persistance de `output_device_name/id/first_channel` en plus de
      l'entrée dans `~/.pulselooper2`, résolution par nom puis id.
  - Latence :
    - `pw_stream_get_time_n()` fournit `delay` + `queued`/`buffered`
      (correction de l'ancienne conversion `rate` erronée) ;
    - `LooperEngine::syncControlState()` rafraîchit en continu la
      compensation auto (`measuredOutputLatencyMs_` / `measuredInputLatencyMs_`
      → `clockCompMs_` / `latencyCompMs_`) quand la latence réelle du graphe
      devient connue ou change, sans écraser un réglage manuel.
  - Backend sélectionnable par CLI et persisté :
    - `--backend <spec>`, syntaxe historique `[workspace] [backend]`,
      `--tui [workspace] [backend]` ;
    - la valeur CLI est écrite dans `audio_backend` de `~/.pulselooper2`
      après validation ; sans argument, la config est réutilisée ;
    - nouveau défaut `auto` : sonde `pipewire` natif en premier puis chaîne
      RtAudio (`pulse` → `pipe` → `jack` → `alsa`).
  - Piège PipeWire identifié et contourné : les positions explicites
    contenant des canaux `AUX*` (ex. `FL,FR,AUX0...`) traversent mal
    l'adaptateur de stream (seuls FL/FR arrivent). Les flux avec positions
    AUX sont donc ouverts non positionnés (liens par ordre de ports, testé
    8 canaux) ; les layouts standards (7.1) gardent leurs positions.
  - Tests :
    - selftest : config backend/output/input channel pair, rafraîchissement
      auto de latence en direct, préservation du manuel ;
    - nouvelle cible `make test-pipewire` (`tests/pipewire_integration.cpp`)
      validée sur PipeWire réel (sink 8 canaux) : loopback sortie→monitor,
      sélection paire canaux 3/4, capture sous-ensemble 2 canaux, capture
      d'un flux `[APP]` généré par un `pw_stream` de test, alias
      `pipewire-app` filtré, latences/quantum exposés ;
    - `make test`, `make test-tsan`, `make test-asan`, `make test-pipewire`
      verts ; `--list-audio pipewire` / `auto` et persistance CLI vérifiés
      par lancements TUI réels (`audio_backend` écrit dans la config).

- [x] **Ordre canonique du fichier de configuration** (`src/core/config.cpp`,
  `src/core/json.cpp/.hpp`) :
  - L'écriture de `~/.pulselooper2` suit désormais un ordre stable et lisible
    (même schéma JSON, même indentation) : `audio_backend`, puis
    `clock_comp_auto`/`clock_comp_ms`, puis le reste par ordre alphabétique
    (`latency_comp_auto`/`latency_comp_ms` regroupés), et les marqueurs
    internes `*_comp_auto_value_ms` en fin de fichier pour ne pas séparer les
    paires auto/ms visibles ;
  - la lecture reste indifférente à l'ordre des clés ;
  - `json::serializeNested()` conserve le rendu imbriqué (tableaux
    `hidden_devices` indentés comme avant) ; test selftest vérifiant l'ordre
    et l'aller-retour d'une config auto-calibrée.

- [x] **Freeze TUI à la sélection d'une sortie PipeWire** (core `core.625385` :
  thread principal dans `queryPipeWireSnapshot` → `pw_main_loop_run`, worker
  de refresh bloqué sur `deviceQueryMutex_`, dernier log
  `openAudio: closing previous streams`) :
  - l'énumération PipeWire synchrone pouvait attendre indéfiniment une
    réponse du serveur (aucun événement reçu, `EnumState` vide dans le core)
    pendant `App::openAudio()` ;
  - énumération réécrite en deux phases (`pw_core_sync` initial pour la
    rafale registry, puis sync après les binds Node/Metadata) et bornée par un
    timer `spa` de 500 ms (`timed out while enumerating PipeWire devices`) ;
  - dernier snapshot réussi mis en cache global et utilisé par
    `PipeWireBackend::openStream()` (y compris le backend de capture) avec
    fallback requête live bornée : sélectionner un device déjà listé ne fait
    plus de requête bloquante sur le thread UI ;
  - `App::openAudio()` ne relance plus `refreshDevices()` sur le thread UI
    (le worker de rafraîchissement s'en charge) ; en cas d'échec
    d'énumération la dernière liste valide est conservée ;
  - validé : timeout réel ~0,52 s sur socket PipeWire muet, lancement TUI
    PipeWire OK, `make test`, `make test-tsan`, `make test-asan`,
    `make test-pipewire` verts.

- [x] **Indicateur visuel d'activité des entrées** (`device_list.hpp/.cpp`) :
  - sur le device d'entrée actif (F2), petit marqueur `[~]` coloré à côté du
    nom du device et de chaque paire `Ch x/y` ;
  - détection sur les peaks par canal : fenêtre glissante 1 s, déclenchement
    si le niveau varie de ≥ 9 dB (max-min en dB) avec plancher de bruit
    -75 dBFS, maintien 350 ms pour éviter le clignotement, disparition quand
    l'entrée redevient stable/silencieuse ;
  - le marqueur du device agrège tous ses canaux, celui d'une paire reflète
    ses deux canaux ; mise à jour au rythme de la boucle UI (~20 ms) sans
    allocation dans le thread audio.
