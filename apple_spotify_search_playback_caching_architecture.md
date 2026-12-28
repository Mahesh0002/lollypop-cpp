# Apple Music and Spotify Search, Playback, Queueing, and Caching

## An engineering breakdown of the user interface, backend request flow, metadata, audio fetching, cache lifecycle, and player engine

**Research date:** 23 December 2026  
**Primary use:** Understand how Apple Music and Spotify make search and playback feel immediate, then translate the strongest architectural ideas into a well-engineered desktop music player.

---

## Executive summary

The most important architectural distinction is this:

> **A search result, a queue entry, a cached audio block, a decoded audio buffer, and an offline download are five different things.**

A polished music application does not normally download every song in a search result or every song in the queue. Search retrieves *catalog records*. The queue usually stores *references and playback instructions*. The playback system resolves the selected reference into an authorized media source, fetches only enough audio to start and sustain playback, decodes a rolling window of audio, and keeps a small amount of upcoming content ready. Metadata and artwork are cached separately from audio. Audio blocks are retained or evicted according to whether playback still needs them, whether they are likely to be replayed, and how much storage is available.

Apple and Spotify both make some of this behaviour visible in public documentation, but neither publishes a complete implementation blueprint for its first-party production player. This document therefore distinguishes three evidence levels:

- **Documented:** Explicitly described by Apple, Spotify, or GStreamer documentation.
- **Strong architectural inference:** A normal implementation pattern that explains the documented behaviour, but is not a claim about the companies' exact private implementation.
- **Not publicly specified:** Internal ranking algorithms, proprietary stream protocols, exact cache keys, chunk sizes, eviction algorithms, and private service topology.

The practical conclusions are:

1. Search should be asynchronous, debounced, cancelable, and independent of audio playback.
2. A track row should render from metadata before its artwork finishes loading. Artwork is a separate asynchronous resource.
3. Selecting a track should enqueue a stable track reference, not copy an audio file into the queue.
4. The player engine should own the current media stream and its decoder/buffers. The UI should observe the engine rather than control its internals directly.
5. Keep the current song's required buffers pinned, prepare the next song in advance, and release the previous song's active playback resources only after the decoder and audio-output pipeline no longer reference them.
6. A previous song may remain in queue history and in the disk cache even after its decoder buffers are gone. **Removing a song from active playback is not the same as deleting every cached byte or forgetting its metadata.**
7. Treat temporary stream cache and intentionally downloaded offline music as separate storage classes.

---

# 1. The mental model: five independent layers

A useful way to understand Apple Music and Spotify is to separate five layers that are often visually collapsed into one Now Playing interface.

| Layer | What it contains | Typical lifetime | What it is not |
|---|---|---|---|
| Search result | Title, artist, album, identifiers, artwork reference, duration, availability hints | Until search results are replaced or cached results expire | Not an audio file |
| Metadata record | More complete song, album, artist, release, and rights-related information | Minutes to months, depending on the field | Not the queue and not the stream |
| Queue entry | A reference to a track plus ordering and playback instructions | Until the queue/history is edited or replaced | Not a copy of the song's bytes |
| Stream cache / playback buffer | A rolling set of compressed audio segments/bytes and decoded samples | Seconds to minutes in memory; potentially longer on disk | Not necessarily an offline download |
| Offline download | An intentionally retained, service-authorized local copy, usually protected by service-specific licensing controls | Until the user removes it, the licence changes, or storage management intervenes | Not just a temporary playback buffer |

This separation answers the central question about queued songs: if a queue contains 30 tracks, the player should not need 30 complete audio files in RAM. It needs 30 lightweight queue entries and, usually, only a small amount of media data for the current track and the next likely track.

## 1.1 A high-level system map

```mermaid
flowchart LR
    UI[Search and library UI] --> SC[Search controller]
    SC --> API[Catalog/search API]
    API --> IDX[Catalog index and ranking]
    IDX --> META[Track, album, artist metadata]
    META --> SC
    SC --> RC[Result cache]
    RC --> UI
    UI --> ART[Artwork loader]
    ART --> AC[Artwork cache]
    AC --> UI

    UI --> Q[Queue model]
    Q --> PC[Playback coordinator]
    PC --> AUTH[Rights, account and playback resolver]
    AUTH --> MEDIA[Authorized media source]
    MEDIA --> NET[Network / CDN fetch]
    NET --> BC[Stream block cache]
    BC --> DEC[Demux and decoder]
    DEC --> PCM[PCM audio buffers]
    PCM --> OUT[Audio device]
    PC --> PREF[Next-track prefetch]
    PREF --> NET
    DEC --> STATE[Playback state and timing]
    STATE --> UI
```

This is a conceptual map, not a diagram of Apple's or Spotify's private infrastructure. The exact server boundaries are proprietary. The separation of catalog/search, metadata, queue, media resolution, buffering, decoding, and UI is the important part.

---

# 2. Search UI: what the user sees and what each component is doing

A search page is more than a text field connected to an endpoint. It is a stateful interaction surface with separate loading, suggestion, result, artwork, and navigation lifecycles.

## 2.1 The search field

The search field generally needs these pieces:

- **Input text:** The literal query the user typed, such as `Toxic`.
- **Clear action:** Clears the query and returns to the initial search state.
- **Focus state:** Controls whether suggestions are displayed and whether the keyboard is active.
- **Debounce state:** Delays the network request briefly while the user is still typing.
- **Request identity:** Identifies the request generated by the current query, so a slow old response cannot overwrite a newer query.
- **Search scope:** Determines whether the query searches songs, albums, artists, playlists, or all supported kinds.
- **Locale/storefront/market:** Determines the regional catalog and localization context.

A search field should update visually on every keystroke, but that does not mean the application should send a request on every keystroke. Spotify's official Web API tutorial demonstrates a 300 ms debounce and explicitly prevents an older result from replacing a newer query's result. The exact interval is an implementation choice, not a Spotify-wide guarantee. [Spotify: Search and browse the catalog](https://developer.spotify.com/personal/documentation/web-api/tutorials/search-catalog).

A sensible implementation uses a short delay—often around 200–350 ms—then cancels the timer or invalidates the earlier request when the query changes again.

## 2.2 Suggestions and autocomplete

Suggestions are not the same as a completed search result page.

They can include:

- Query completions: suggested words or phrases.
- Known artists, albums, or songs that resemble the text.
- Recent searches, which may be local to the user's account/device.
- Popular or personalized destinations, depending on the product.

**Apple — documented API surface:** Apple Music exposes a catalog search-suggestions endpoint. It accepts a term and can request `terms` and/or `topResults`; the top-result resource types can include songs, albums, artists, playlists, stations, and other catalog resources. Apple also exposes a separate search-hints endpoint. These APIs establish that suggestions and full catalog search are separate operations. [Apple: Get Catalog Search Suggestions](https://developer.apple.com/documentation/applemusicapi/get-catalog-search-suggesions) · [Apple: Get Catalog Search Hints](https://developer.apple.com/documentation/applemusicapi/get-catalog-search-hints).

**Spotify — documented user-facing behaviour:** Spotify supports searching across songs, albums, artists, playlists, podcasts, audiobooks, genres, moods, and profiles. It also documents lyrics search and advanced query filters. [Spotify Support: Search](https://support.spotify.com/us/article/search/).

The exact suggestion-ranking model used by either first-party app is not public. It is reasonable to expect the ranking to combine text matching with market availability and other product signals, but the exact weights should not be guessed.

## 2.3 Search results and result sections

A result screen commonly uses several result groups rather than one flat list:

1. **Best/top result:** A prominent candidate, often with larger artwork or a more expressive card.
2. **Songs:** Compact rows with title, artist, album, duration, and quick actions.
3. **Artists:** Image/avatar, artist name, and navigation to an artist page.
4. **Albums:** Cover artwork, album title, artist, release year or type.
5. **Playlists and other content:** Cover, title, owner/curator, and content type.
6. **More results / see all:** Opens a full category-specific list or fetches another page.

The exact order and visual treatment change across mobile, desktop, product experiments, and app releases. These are UI patterns, not a promise that every Apple Music or Spotify screen always renders every section.

### Result-row anatomy

A well-designed song row usually contains:

- A fixed-size artwork thumbnail.
- Primary text: song title.
- Secondary text: artist and possibly album.
- Optional duration, explicit-content marker, audio-quality badge, or availability indicator.
- A playing/queued indicator when relevant.
- A primary click target that plays or opens the item, depending on the surface.
- A context menu for actions such as Add to Queue, Play Next, Add to Playlist, Go to Album, Go to Artist, or Save.

The important performance detail is that the row should not wait for the artwork download before it exists. Render the row immediately using metadata and a placeholder. Load the image independently and replace the placeholder when the image arrives.

## 2.4 Apple Music search: relevant visible and API concepts

Apple's catalog is regional. The Apple Music API search route is storefront-scoped:

```http
GET https://api.music.apple.com/v1/catalog/{storefront}/search
    ?term=Toxic
    &types=songs,albums,artists
    &limit=25
```

The documented search endpoint accepts a search term, requested resource types, a result limit, an offset for pagination, and optional localization. The documented default limit is 5 and the maximum is 25. [Apple: Search for Catalog Resources](https://developer.apple.com/documentation/applemusicapi/search-for-catalog-resources-%28by-type%29).

Apple distinguishes:

- **Apple Music Catalog:** The public catalog of Apple Music resources.
- **Personal iCloud Music Library:** Items the user has added to their personal library, including Apple Music items and some content that may not exist in the public catalog.

This distinction matters for a search implementation. Searching the global catalog and searching the user's library are related but not identical queries. [Apple Music API overview](https://developer.apple.com/documentation/applemusicapi).

An Apple Music result can expose attributes such as song title, artist name, album name, artwork, and other song-specific metadata. Artwork is represented as a structured object; MusicKit's artwork API can generate a URL for a requested width and height rather than forcing the UI to fetch the largest image for every row. [Apple: Songs.Attributes](https://developer.apple.com/documentation/applemusicapi/songs/attributes-data.dictionary) · [Apple: Artwork](https://developer.apple.com/documentation/musickit/artwork).

## 2.5 Spotify search: relevant visible and API concepts

Spotify's public Web API exposes:

```http
GET https://api.spotify.com/v1/search
    ?q=track:Toxic%20artist:Britney%20Spears
    &type=track
    &limit=10
    &market=IN
```

The `q` parameter accepts a search string and field filters. The documented filters include `track`, `artist`, `album`, `year`, `genre`, `isrc`, and certain album-specific tags. The endpoint can return multiple resource types in one request. It also supports an optional best-match result. [Spotify: Search for Item](https://developer.spotify.com/personal/documentation/web-api/reference/search).

Spotify documents user-facing advanced search examples such as `track:`, `artist:`, `album:`, `year:`, `genre:`, and `label:`. It also documents lyrics search: a user can search for at least three words from a lyric and matching songs may be marked as a lyrics match. [Spotify Support: Search](https://support.spotify.com/us/article/search/).

Spotify's public search API currently documents a default of 5 results per type and a maximum of 10 per type, with an `offset` for pagination. That limit is for the public Web API; it should not be treated as evidence that the first-party Spotify app internally uses the same page size or endpoint. [Spotify: Search for Item](https://developer.spotify.com/personal/documentation/web-api/reference/search).

## 2.6 UI states that should be designed explicitly

Do not implement search as just `loading = true/false`. At minimum, distinguish:

| State | UI behaviour |
|---|---|
| Empty / unfocused | Show the normal search landing surface or recent items, if appropriate |
| Empty / focused | Show recent searches, discovery shortcuts, or suggestions |
| Typing | Update the text immediately; wait for debounce before the request |
| Suggestions loading | Show a lightweight progress cue without replacing the input |
| Results loading | Keep stable layout; optionally retain old results with a subtle refresh state |
| Results available | Show grouped results and progressive artwork loading |
| No results | Show a useful empty state, not a blank page |
| Offline | Show cached results if valid and indicate that fresh search is unavailable |
| Rate limited | Respect server retry guidance; avoid hammering the endpoint |
| Authentication/entitlement error | Explain which action needs account access or a subscription |
| Stale result | Ignore it if a newer query has been issued |

A smooth UI is largely the result of these states being deliberate rather than improvised.

---

# 3. What actually happens when the user searches for “Toxic”

Assume the user types `Toxic` and intends to play a particular recording, for example Britney Spears' “Toxic”. The example is illustrative: the same title may match multiple artists, versions, remasters, compilations, or live recordings.

## 3.1 Step-by-step request path

```mermaid
sequenceDiagram
    participant U as User
    participant UI as Search UI
    participant C as Search controller
    participant API as Catalog API
    participant S as Search/index service
    participant M as Metadata store
    participant A as Artwork loader

    U->>UI: Types "Toxic"
    UI->>C: Query changed
    C->>C: Normalize + debounce
    C->>C: Cancel/invalidate older request
    C->>API: Search term + types + market/locale
    API->>S: Search request
    S->>M: Resolve matching catalog records
    M-->>S: Track/album/artist metadata
    S-->>API: Ranked resource records
    API-->>C: JSON result page
    C->>C: Validate request generation
    C-->>UI: Publish grouped results
    UI->>A: Request artwork variants
    A-->>UI: Artwork arrives independently
```

The API gateway, search cluster, index technology, ranking stages, and metadata stores in this diagram are conceptual service roles. Apple and Spotify do not publicly disclose enough information to reconstruct their private request topology.

### Step 1 — Input and normalization

The UI receives each keystroke. The controller can trim leading/trailing whitespace, normalize Unicode, and build a stable query key. A good query key includes more than the text:

```text
provider + normalized_query + resource_types + market + locale + filter_set
```

The same text can legitimately produce different results for different regions, resource types, and filters.

### Step 2 — Debounce and stale-request protection

If the user types `T`, then `To`, then `Tox`, then `Toxic`, sending four full requests is wasteful. Debouncing waits until typing pauses. The Spotify tutorial demonstrates this approach and also demonstrates an `ignore` guard so a late response for an earlier query cannot overwrite a later one. [Spotify search tutorial](https://developer.spotify.com/personal/documentation/web-api/tutorials/search-catalog).

A stronger implementation can combine:

- Debounce timer cancellation.
- HTTP request cancellation where supported.
- Monotonically increasing request-generation IDs.
- In-flight request deduplication for identical query keys.

Cancellation is an optimisation. The generation check is the correctness guarantee: even if the network request cannot be stopped, its obsolete result must not update the current screen.

### Step 3 — Catalog search

The request goes to a catalog/search interface, not to the audio decoder. The search system looks for records that match the text and the requested resource types. A public API may return songs, albums, and artists together.

The exact ranking algorithm is private. Typical search systems can consider exact title matches, artist matches, token matches, aliases, locale, popularity, release context, and availability. This list describes plausible ranking inputs, not the known internal ranking formula of either service.

### Step 4 — Result records are returned

The search response contains resource metadata and stable identifiers. For a track, that can include:

- Provider track ID or URI.
- Track title.
- One or more artist identities.
- Album identity and album title.
- Duration.
- Artwork URL or artwork template.
- Track/disc position.
- Market or playability information, where provided.
- External identifiers such as an ISRC, where provided.
- Links to retrieve fuller resource details.

It does **not** mean that the full song's audio bytes have been retrieved. Spotify's public Web API describes catalog objects; Apple's public catalog API describes song resources. Playback is a separate concern.

### Step 5 — Render metadata immediately; fetch artwork asynchronously

The UI can show title, artist, album, and a placeholder before artwork arrives. Artwork should be requested at an appropriate size for its display slot. A small result row should not download a huge full-screen image.

Spotify's result objects expose image URLs and dimensions. Apple's MusicKit `Artwork` exposes dimensions and a URL-generation method for a requested size. [Spotify Search response](https://developer.spotify.com/personal/documentation/web-api/reference/search) · [Apple Artwork](https://developer.apple.com/documentation/musickit/artwork).

### Step 6 — The user selects a result

The selected row provides a provider-specific resource reference. The application adds a queue entry or replaces the current queue, depending on the action. The player then asks the playback subsystem to resolve and prepare that item.

At this stage, the application must keep the selected *track identity* separate from the exact playable *media source*. Regional rights, explicit-content settings, subscription level, and alternate releases can affect which source is playable.

---

# 4. Metadata: what a music item actually consists of

One of the easiest ways to make a music player unreliable is to treat a track as just `{title, artist, path}`. A music catalog has multiple related entities and many fields that change at different rates.

## 4.1 A practical metadata model

| Entity | Important fields | Why it exists separately |
|---|---|---|
| Track / recording | Provider ID, title, duration, explicit flag, ISRC, track number, disc number, version, availability | Identifies a specific catalog track or recording instance |
| Album / release | Album ID, title, release date, label, type, total tracks, artwork | One recording can appear on multiple releases or compilations |
| Artist | Artist ID, display name, aliases, image, external profile | Artists are shared across many tracks and albums |
| Artwork | Resource URL, dimensions, variant, cache key, dominant colours if supplied | Images need their own sizing, loading, and eviction policy |
| Rights / availability | Market, subscription requirement, explicit restriction, licence state | A result can exist in the catalog but not be playable for this account/market |
| Playback resource | Opaque provider reference, resolved media variant, short-lived authorisation context | Playback needs a playable source, not merely a metadata record |
| Queue entry | Unique queue-entry ID, track reference, origin, insertion position, optional start/end time | The same track can appear more than once in a queue |

## 4.2 Track identity is not the same as display text

Two tracks can both be named `Toxic`. Even a title plus artist can be ambiguous when there are live versions, remasters, clean edits, regional releases, and compilations.

Use provider IDs as the primary identity within that provider. Keep cross-provider matching as a separate layer. An ISRC can help identify a recording across catalogues, but it should not be the only key: alternate versions can have different identifiers, and metadata can be incomplete or inconsistent.

A robust identity record might look like:

```json
{
  "provider": "spotify",
  "provider_track_id": "provider-specific-id",
  "provider_uri": "spotify:track:provider-specific-id",
  "isrc": "optional-recording-identifier",
  "title": "Toxic",
  "artists": [
    { "provider_artist_id": "artist-id", "name": "Britney Spears" }
  ],
  "album": {
    "provider_album_id": "album-id",
    "title": "In the Zone"
  },
  "duration_ms": 198000,
  "disc_number": 1,
  "track_number": 5,
  "explicit": false
}
```

The values above are illustrative placeholders, not a live catalog response.

## 4.3 Apple and Spotify metadata differences

**Apple:** The Apple Music API separates the public catalog from the user's personal iCloud Music Library. A song resource can expose structured attributes including `albumName`, `artistName`, `artwork`, and other fields. [Apple Music API overview](https://developer.apple.com/documentation/applemusicapi) · [Songs.Attributes](https://developer.apple.com/documentation/applemusicapi/songs/attributes-data.dictionary).

**Spotify:** Spotify track objects expose a track ID and URI, title, duration, artists, album, external IDs, availability-related fields, and other metadata. Spotify's response can include `is_playable`, restrictions, and relinking information where market-aware resolution applies. [Spotify Get Track](https://developer.spotify.com/personal/documentation/web-api/reference/get-track).

## 4.4 Metadata should be fetched in stages

Do not fetch every possible relationship for every result row.

A good staged approach is:

- **Search response:** Enough to draw the result row.
- **Track detail:** Fetch when the user opens a detail page or needs extra fields.
- **Album detail and track list:** Fetch when the user opens the album, or prefetch a small amount when it is clearly the next interaction.
- **Artist detail and discography:** Fetch when the user opens the artist page or scrolls to that section.
- **Lyrics / credits / high-resolution artwork:** Fetch only when the user opens the relevant view or the current player needs it.

Spotify explicitly recommends caching relatively stable catalog data and fetching data when the user asks for it rather than eagerly loading content that may never be viewed. [Spotify: Rate limits and avoiding unnecessary API calls](https://developer.spotify.com/business/documentation/web-api/concepts/rate-limits-business).

---

# 5. From a selected song to actual audio

This is the most important boundary in the entire design.

## 5.1 Search does not fetch the playable song

A search API returns catalog information. It is not a general-purpose download endpoint for the full recording.

When the user presses Play, a separate playback path must:

1. Receive the selected track reference.
2. Confirm that the item is valid and playable for the user's region/account/settings.
3. Resolve the playable source or delegate resolution to the authorised music SDK/player.
4. Obtain whatever short-lived session, URL, manifest, licence, or key material the service requires.
5. Fetch enough media data to prepare playback.
6. Decode the media into audio samples.
7. Deliver samples to the operating system's audio output.

The exact internal messages, stream manifests, codecs, encryption schemes, CDN layout, and signed-URL mechanisms of Apple Music and Spotify are not fully documented publicly. The sequence above is an architectural model, not a claim about their private wire protocols.

## 5.2 Apple Music: the documented queue-to-audio boundary

Apple's WWDC26 MusicKit session makes a particularly useful distinction explicit:

- The MusicPlayer first loads the queue.
- It then has to load the audio assets before it can output music.
- Calling `prepareToPlay()` when the next item is known buffers the starting queue entry and reduces the time before playback begins.
- Queue initialisers for containers such as albums or playlists can lazily load their items, reducing initial load time.

[Apple WWDC26: Integrate MusicKit into your app](https://developer.apple.com/videos/play/wwdc2026/254/) · [MusicPlayer.prepareToPlay()](https://developer.apple.com/documentation/musickit/musicplayer/preparetoplay%28%29).

That is a direct confirmation of the core design: **loading a queue and preparing audio are separate phases**.

Apple also documents two different player roles:

- `SystemMusicPlayer` controls the Music app's player state.
- `ApplicationMusicPlayer` plays music within the calling app's own player context.

The system player continues playing when the app moves to the background. MusicKit's application player exposes more direct queue control to the app. [Apple: SystemMusicPlayer](https://developer.apple.com/documentation/musickit/systemmusicplayer) · [Apple WWDC26 MusicKit session](https://developer.apple.com/videos/play/wwdc2026/254/).

Apple publishes the broader HLS and FairPlay technologies used to deliver protected media on Apple platforms. HLS supports media delivery over ordinary HTTP/CDN infrastructure and can adapt between bit-rate variants; FairPlay protects streaming media through encryption and key exchange. These public technology descriptions do **not** establish every implementation detail of Apple Music's production stream path. [Apple: HTTP Live Streaming](https://developer.apple.com/documentation/http-live-streaming) · [Apple: FairPlay Streaming](https://developer.apple.com/streaming/fps/).

## 5.3 Spotify: the documented player boundary

Spotify's public documentation separates catalog search from player control and playback state.

The Web Playback SDK exposes:

- A `ready` event when the browser player is connected and ready to stream.
- A local playback state containing position, duration, and track-window information.
- The current track and next tracks in the local player's `track_window`.
- `nextTrack()` and `previousTrack()` controls.
- A `player_state_changed` event when the local playback state changes; Spotify notes it may also fire at intervals.

[Spotify Web Playback SDK reference](https://developer.spotify.com/personal/documentation/web-playback-sdk/reference).

The Web API separately exposes endpoints for reading playback state, reading the user's queue, and requesting the next or previous track. The queue endpoint returns `currently_playing` and queued track/episode objects. [Spotify Get Queue](https://developer.spotify.com/personal/documentation/web-api/reference/get-queue) · [Spotify Get Playback State](https://developer.spotify.com/personal/documentation/web-api/reference/get-information-about-the-users-current-playback) · [Spotify Skip to Next](https://developer.spotify.com/personal/documentation/web-api/reference/skip-users-playback-to-next-track) · [Spotify Skip to Previous](https://developer.spotify.com/personal/documentation/web-api/reference/skip-users-playback-to-previous-track).

The SDK's documented `track_window` is especially relevant to the idea of a moving playback window: the player exposes the current track and the next track candidates without requiring the UI to own the media decoder.

Spotify does not publicly specify the proprietary stream-fetch and audio-cache internals used by its desktop/mobile applications. Its support documentation does, however, state that it stores parts of music and podcasts as cache to reduce playback lag. [Spotify Support: Storage information](https://support.spotify.com/dj-en/article/storage-information/).

## 5.4 Availability and track substitution

Catalog identity and playable identity can differ.

Spotify documents **track relinking**: if the requested recording is unavailable in the user's market but an equivalent linked version is available, the API can return the playable version while retaining information about the originally requested item in `linked_from`. The response can also report `is_playable` and a restriction reason. [Spotify: Track Relinking](https://developer.spotify.com/business/documentation/web-api/concepts/track-relinking).

This is why a player should not assume that a row's display identity is always identical to the stream identity. Keep both:

- **Requested/catalog identity:** What the user selected and what should remain in their library/playlist history.
- **Resolved playback identity:** The authorised playable instance actually sent to the playback engine.

Do not overwrite the user's original selection merely because a playback resolver chooses an alternate playable source.

---

# 6. The audio pipeline: what remains inside the player engine

The player engine is not the queue. It is the component that turns a media source into timed audio output and maintains transport state.

## 6.1 Conceptual stages

```mermaid
flowchart LR
    SRC[Local file or authorised stream source]
    SRC --> BUF[Compressed-byte / segment buffer]
    BUF --> DEMUX[Demuxer / parser]
    DEMUX --> DEC[Codec decoder]
    DEC --> PCM[Decoded PCM ring buffers]
    PCM --> MIX[Volume / DSP / optional crossfade]
    MIX --> SINK[Audio device sink]
```

The exact source and decoder chain depend on the container, codec, transport, and platform. A music player typically does not store a complete decoded copy of the song in memory. It decodes a rolling region and submits samples at the audio device's required pace.

## 6.2 Three different meanings of “buffer”

The word *buffer* is often used too loosely. Separate these:

1. **Network/stream buffer:** Compressed data received from the source but not necessarily decoded yet.
2. **Decoder/PCM buffer:** Decoded audio samples waiting to be consumed by the mixer/audio sink.
3. **Persistent disk cache:** Compressed data saved for possible reuse after it is no longer in RAM.

A player's in-memory PCM buffers are usually small rolling windows. For perspective, 44.1 kHz, stereo, 16-bit PCM requires roughly 176,400 bytes per second, or about 10.6 MB per minute. A three-minute song decoded in full would be about 31.8 MB before other overhead. A 32-bit-float stereo pipeline would use roughly twice that. Keeping a few seconds ready is far more economical than keeping every queued song fully decoded.

## 6.3 The player engine should be long-lived

A good design keeps one playback coordinator and one stable audio-output path alive across track changes. It changes the source or current media item; it does not rebuild the entire UI or create a completely new audio subsystem for every song.

The engine typically owns or coordinates:

- Current source and resolved media identity.
- Decoder and demuxer state.
- Compressed input buffer.
- Decoded PCM buffers.
- Current playback position and duration.
- Seek state and stream timestamp mapping.
- Output device and audio format negotiation.
- Volume, mute, and audio effects.
- Buffering and underflow state.
- Transition state, such as gapless switch or crossfade.

The queue model owns the order of entries. The playback coordinator asks the engine to prepare or switch to the next source. The UI observes state events such as `Loading`, `Buffering`, `Playing`, `Paused`, `Seeking`, `Ended`, and `Error`.

## 6.4 GStreamer relevance for a Linux desktop player

GStreamer documents `playbin3` as a high-level player element that can select decoders automatically, extract common metadata through tag messages, and handle network buffering. The application still needs to respond to `BUFFERING` messages and manage the pipeline's desired state. [GStreamer: playbin3](https://gstreamer.freedesktop.org/documentation/playback/playbin3.html).

GStreamer's `queue2` decouples producer and consumer threads, supports bounded buffering, and can optionally use a temporary file for buffered data. [GStreamer: queue2](https://gstreamer.freedesktop.org/documentation/coreelements/queue2.html).

GStreamer's playback design notes describe `urisourcebin` as the source-selection and buffering layer and explain that the newer playback elements aim to reuse elements where possible to reduce CPU, memory, and latency. The `about-to-finish` signal gives an application a point at which it can provide the next URI ahead of the transition. [GStreamer: Gapless and instant URI switching](https://gstreamer.freedesktop.org/documentation/additional/design/playback-gapless.html).

For a first robust implementation, `playbin3` is a good baseline. Move to a custom pipeline only when there is a concrete need for custom source handling, a custom cache, two-deck crossfading, specialised DSP, or a visualizer branch that cannot be cleanly handled through the simpler arrangement.

---

# 7. Queue design: what is queued, and what is not

## 7.1 A queue is a list of references and instructions

A queue entry should be lightweight. It can contain:

```cpp
struct QueueEntry {
    Uuid entry_id;                 // unique for this position in the queue
    TrackRef track;                // provider/local-library identity
    QueueOrigin origin;            // search, album, playlist, manual add, etc.
    std::optional<double> start_s; // optional clip start
    std::optional<double> end_s;   // optional clip end
};
```

Do not use the track ID as the queue-entry ID. The same song can appear twice in a queue, possibly from different sources or at different positions. Queue identity and track identity solve different problems.

The queue should not contain:

- A full copy of the audio file for every entry.
- A decoder instance for every queued song.
- A full-resolution artwork bitmap for every track.
- A separate audio device or output pipeline per track.

Those belong to other subsystems and are loaded only when useful.

## 7.2 “Play now”, “Play next”, and “Add to queue” are distinct operations

A music app usually needs at least three semantics:

- **Play now:** Replace or interrupt the current playback sequence and start the selected item.
- **Play next:** Insert the selected item immediately after the current entry, while allowing the current track to finish.
- **Add to queue:** Append it to the upcoming queue or another defined insertion position.

Apple MusicKit's queue API exposes insertion positions. Its `afterCurrentEntry` position is described as similar to the Music app's Play Next behaviour: the inserted item is queued to play next and the current item is allowed to finish. [Apple: Queue insertion position](https://developer.apple.com/documentation/musickit/musicplayer/queue/entryinsertionposition/aftercurrententry).

The Apple MusicKit queue is a collection of playable entries, exposes a `currentEntry`, and supports insertion of one or more playable items. [Apple: MusicPlayer.Queue](https://developer.apple.com/documentation/musickit/musicplayer/queue) · [Apple: currentEntry](https://developer.apple.com/documentation/musickit/musicplayer/queue/currententry).

Spotify's public Web API similarly separates playback queue state from the current playback state and exposes an endpoint to add an item to the queue. The queue response contains the current item and queued objects. [Spotify Get Queue](https://developer.spotify.com/personal/documentation/web-api/reference/get-queue).

## 7.3 The moving playback window

The UI often behaves as though a small window moves through the queue:

```text
                PREVIOUS          CURRENT           NEXT
              ┌──────────┐      ┌──────────┐      ┌──────────┐
Queue:        │ Track A  │ ---> │ Track B  │ ---> │ Track C  │ ---> Track D ...
              └──────────┘      └──────────┘      └──────────┘
                                    ^
                              current cursor
```

This is a logical window, not a statement that the engine has all three tracks decoded simultaneously.

For an ordinary player:

- **Previous:** May remain in history and may have cached compressed bytes, but its active decoder/PCM buffers are no longer required after the transition completes.
- **Current:** Has the active source, decoder, timing state, and a rolling audio buffer.
- **Next:** Has metadata ready and may have a prepared source or initial compressed bytes buffered.

A player supporting gapless playback or crossfade may temporarily prepare the next track in a second decoder path. That is a deliberate short-lived overlap, not a reason to keep every queue entry loaded.

## 7.4 Queue, history, and playback window are separate collections

Do not conflate:

- **Upcoming queue:** Items that are still scheduled to play.
- **Play history:** Items that have already played.
- **Current entry:** The item currently owning playback.
- **Prefetch window:** Items whose metadata/artwork or initial audio is being prepared.

History can outlive the queue. Cache entries can outlive both. The user may press Previous even when the earlier track is no longer in the upcoming queue, so navigation history needs its own semantics.

---

# 8. Cache architecture: the part that makes playback feel seamless

Caching is not one directory and not one LRU list. A mature player has several caches with different objects, budgets, lifetimes, and eviction rules.

## 8.1 Cache layers

| Cache | Stores | Location | Typical policy | Must it survive an app restart? |
|---|---|---|---|---|
| Search-result cache | Query → page of track/album/artist references | Memory; optionally persistent DB | Short TTL; key includes market, locale, filters, types | Optional |
| Metadata cache | Track, album, artist, release records | Memory + SQLite or equivalent | Longer TTL; field-aware invalidation | Usually yes |
| Artwork cache | Resized cover images and thumbnails | Memory + disk | LRU/size-bounded; URL/version key | Yes for disk cache |
| Stream/byte cache | Compressed audio blocks or media segments | Memory + temporary disk | Bounded LRU; pin active blocks | Optional; temporary cache may survive restart |
| Decode/PCM buffers | Small rolling decoded sample window | RAM only | Bounded ring buffers | No |
| Offline-download store | User-requested offline media under the provider's rules | Persistent storage | Explicit pin/unpin and user-visible management | Yes |

### Critical distinction

The **queue does not own the cache**. Queue entries express playback intent. A cache manager decides which media blocks remain in memory or on disk. The playback engine holds leases/references to the blocks it is currently consuming. This separation prevents queue edits from corrupting an active decoder and prevents every queued track from consuming a full file's worth of memory.

## 8.2 Spotify: what is explicitly documented about caching

Spotify's support page directly states that Spotify uses device storage to:

- Store parts of music and podcasts as cache so playback can run without lagging.
- Store downloaded music and podcasts for offline playback.

It also documents a cache limit. The cache may temporarily exceed the configured target during use, then Spotify removes cached items during regular cleanup. A smaller cache limit may affect playback and increase data usage. [Spotify Support: Storage information](https://support.spotify.com/dj-en/article/storage-information/).

Spotify distinguishes downloads from cache. On iPhone, downloads are stored in encrypted form; the operating system can remove unused stored data to make room. On Android, downloads can be stored on an available external SD card. The exact file layout, encryption format, chunk size, cache index, and eviction algorithm are not published on that support page.

This supports a useful model:

- The cache is a performance layer and can be cleaned up.
- Offline downloads are a separate, intentionally retained category.
- The player does not need the entire next queue in RAM.
- Aggressively reducing cache capacity can increase buffering and network use.

It does **not** reveal whether Spotify uses pure LRU, LFU, a hybrid policy, per-track pin counts, fixed-size blocks, or a particular on-disk database. Those details should be marked unknown rather than invented.

## 8.3 Apple: what is publicly documented about caching

Apple's storage documentation explains that cached music, video, and photo content can be created when content is streamed or viewed to make subsequent access faster, and that the device removes such cached files when it needs space. It also explains that cached content can be reported under a general “Other” storage category. [Apple Support: Check storage on iPhone and iPad](https://support.apple.com/en-la/108429).

Apple separately documents adding Apple Music items to a library and downloading them to a device for offline listening. Streaming and offline download are therefore distinct user-facing operations. [Apple Support: Download music from Apple Music](https://support.apple.com/en-in/118288) · [Apple Support: Add and download music on Mac](https://support.apple.com/en-gb/guide/music/-mus02acedfe/mac).

Apple's public docs do not disclose Apple Music's private cache database, exact eviction order, per-track retention window, byte-range policy, or the exact relationship between Music app buffering and operating-system storage purging.

## 8.4 Recommended cache hierarchy for a desktop player

For a locally owned music library plus authorised remote catalog metadata, use these layers:

### L0 — In-memory UI cache

Stores the data needed to keep the current screen responsive:

- Last search result pages.
- Currently visible row models.
- A small artwork bitmap cache for visible rows.
- Current queue projection.
- Current track display state.

This cache should be cheap to discard. The application can rebuild it from SQLite and the current playback state.

### L1 — Persistent metadata database

SQLite is appropriate for:

- Tracks and provider IDs.
- Artists and albums.
- Track-to-album and track-to-artist relations.
- Local file path/URI and file identity.
- Duration, codec, bitrate, sample rate, channels, replay gain, and tags for local files.
- Search history and optionally cached query pages.
- Queue/history persistence, if desired.

Metadata is tiny compared with audio. It is reasonable to retain it after a track stops playing. Removing a song from a playback queue should not erase its metadata.

### L2 — Artwork disk cache

Store resized images rather than only the largest original. Use a key such as:

```text
provider + artwork_resource_id_or_url + requested_width + requested_height + format
```

Keep a memory cache for recently displayed bitmaps and a disk cache for reuse across launches. Write to a temporary filename and atomically rename only after the image has downloaded and decoded successfully. Do not let two rows download the same image independently when the same cache key is already in flight.

### L3 — Compressed audio stream cache

For content the application is legally and technically authorised to cache, divide the stream into independently addressable blocks or media segments.

A block identity might be:

```text
source_id + media_variant + segment_or_byte_range + content_version
```

A production key should also account for any relevant entitlement/rights scope. Do not persist expiring signed URLs or decryption keys as if they were stable identifiers.

The cache should track:

- Block size and byte range/segment number.
- Download completion and integrity status.
- Last access time.
- Whether the block is currently pinned by playback.
- Whether the block is part of an explicit offline download.
- Content version/ETag or equivalent validator, where the source provides one.
- Retry/error state.

Only mark a block complete after the whole block has arrived and passed the chosen validation. Partial files should never be mistaken for complete reusable cache entries.

### L4 — PCM and decoder buffers

These are small, short-lived, in-memory buffers owned by the pipeline. Do not put them in the persistent cache. They should be bounded and consumed by the audio thread at a predictable pace.

### L5 — Explicit offline library

Treat this as a different product feature with explicit UI and storage accounting. A user-requested offline file is pinned until the user deletes it or a service/licence policy requires otherwise. Temporary stream blocks are eligible for automatic eviction.

For commercial catalog services, use the service's authorised playback SDK or documented integration path. Do not attempt to turn catalog metadata APIs into audio downloaders.

## 8.5 Cache keys: avoid collisions and incorrect reuse

A cache key such as `Toxic.mp3` or `artist-title` is unsafe. It can collide across remasters, clean versions, regional releases, and multiple providers.

Use different keys for different resources:

| Resource | Recommended identity |
|---|---|
| Provider metadata | Provider + provider resource ID + market/locale where relevant |
| Local audio file | Canonical path/URI + size + modification time, optionally content hash |
| Recording-level match | ISRC plus provider-specific IDs and validation metadata; never assume ISRC alone is perfect |
| Artwork | Provider image resource/URL + requested dimensions + image version |
| Stream blocks | Resolved media identity + media variant + block/segment index + content version |
| Search results | Normalised query + provider + requested types + filters + market + locale |

Do not cache account-sensitive playability as a permanent property of a global track record. A track can be playable for one market, subscription, or explicit-content setting and unavailable for another.

---

# 9. What happens to the previous song after the player moves forward?

This is where a lot of first implementations accidentally do the wrong thing. A song does not have to be erased from every cache when playback moves to the next song.

## 9.1 Correct lifecycle

Assume the queue is:

```text
A → B → C → D
```

The user is listening to B. The engine is preparing C.

At this moment:

- B is the **current** entry.
- C is the **next** entry.
- A is in **history/previous**.
- D is queued but not yet important enough to fetch audio for.

The cache might hold:

- B's compressed blocks around the current playhead.
- B's decoded PCM ring buffer.
- C's first compressed blocks or a prepared stream source.
- Artwork for B and C.
- Metadata for A, B, C, and D.

When B ends and C becomes current:

1. The playback coordinator marks C as current.
2. The engine completes the transition and switches its active source/decoder state.
3. Once no decoder, mixer, callback, or asynchronous write still references B's old buffers, those active PCM buffers can be released or reused.
4. B's compressed blocks lose their **active playback pin**. They may remain on disk as reusable cache entries until eviction.
5. B's metadata and queue-history record remain available.
6. D becomes a candidate for prefetch after C is safely prepared.

**The old audio buffer is released because its consumers have finished with it—not because the UI deleted the previous queue row.**

## 9.2 Reference counts or leases prevent use-after-free

The cache manager should not delete a block merely because the current-track pointer changed. The decoder or a background read may still be using it.

Use one of:

- Reference-counted cache blocks.
- Explicit cache leases/pins.
- A generation-based lifetime system.

A block is evictable only when:

```text
complete == true
AND active_playback_pins == 0
AND offline_pin == false
AND no_inflight_reader_or_writer == true
```

The exact additional criteria are policy decisions. The critical rule is that a block in active use must not be evicted.

## 9.3 Why not delete B's cached audio immediately?

Because the user might:

- Press Previous.
- Seek backwards while the previous track is still current.
- Replay B from history.
- Return to B through a playlist or album.
- Experience a short network interruption where cached blocks are useful.

Keeping B's compressed data briefly can save network traffic. Keeping B's entire decoded PCM buffer is usually unnecessary.

A sensible policy is:

- Release old PCM buffers promptly after the output pipeline no longer references them.
- Remove the old track's active playback pin.
- Keep compressed blocks eligible for LRU eviction.
- Retain recent previous-track blocks for a short grace period if the disk budget allows.
- Never evict explicit offline downloads through the ordinary stream-cache LRU.

## 9.4 LRU is useful, but a pure LRU is not enough

A pure least-recently-used policy can evict an upcoming track that has been prefetched but has not yet been consumed, or retain a huge recently played file while a tiny next-track block is needed.

Use a **priority-aware, pin-aware LRU**:

1. Non-complete or corrupt temporary files: cleanup/retry separately.
2. Unpinned stream blocks not recently used: evict first.
3. Recently consumed previous-track blocks: retain only while budget permits.
4. Upcoming prefetch blocks: protect with a temporary prefetch pin.
5. Current-track blocks required for the read window: hard pin.
6. Explicit offline downloads: separate pinned storage class.

When the cache is over budget, evict low-priority unpinned blocks first. A cache target may be temporarily exceeded during a burst, but the manager should schedule cleanup after the burst rather than interrupting playback mid-read.

## 9.5 A practical state transition

```mermaid
stateDiagram-v2
    [*] --> Queued
    Queued --> Prefetching: becomes next candidate
    Prefetching --> Prepared: source / initial data ready
    Prepared --> Playing: current entry advances
    Playing --> RecentlyPlayed: track ends or is skipped
    RecentlyPlayed --> Evictable: playback lease released
    Evictable --> Cached: retained under cache budget
    Evictable --> Deleted: LRU / storage pressure
    Cached --> Prefetching: replayed or selected again
    Playing --> Paused: user pauses
    Paused --> Playing: user resumes
    Playing --> Seeking: user seeks
    Seeking --> Playing: new position buffered
```

`RecentlyPlayed`, `Cached`, and `Deleted` are conceptual cache states. The player may maintain more detailed states internally.

---

# 10. How Previous, Next, Seek, and the player window should behave

## 10.1 Next

When the user presses Next:

1. The queue coordinator selects the next eligible queue entry, accounting for shuffle/repeat rules.
2. If that entry has already been prepared, use it immediately.
3. Otherwise, resolve the source and buffer the minimum start window required by the engine.
4. Switch the current entry and publish the new playback state.
5. Release the previous engine resources when safe.
6. Schedule the new next candidate for prefetch.

A Next action should not synchronously fetch the entire next track before returning to the UI thread. The UI should respond immediately and display a loading/buffering state if the media source is not yet prepared.

## 10.2 Previous

Previous has two common behaviours, and the product needs to choose deliberately:

- If the playhead is beyond a threshold near the beginning (often a few seconds), Previous restarts the current song.
- Otherwise, Previous selects the preceding item in playback history/queue.

This is a product convention, not a universal protocol requirement. Apple and Spotify expose previous-track/previous-entry controls, but their internal UI thresholds and exact history rules can vary by app surface and version. [Apple MusicPlayer controls](https://developer.apple.com/videos/play/wwdc2026/254/) · [Spotify Web Playback SDK](https://developer.spotify.com/personal/documentation/web-playback-sdk/reference).

When moving to the previous song, the engine can reuse retained compressed blocks if available. If the cache no longer contains them, it fetches them again. The queue/history record is enough to identify what should play; the audio bytes are a separate matter.

## 10.3 Seek

Seeking within a track is not the same as pressing Next. The playback system must map a target time to a media byte range or segment boundary, fetch or reuse the relevant compressed data, reset/retarget the decoder timestamp, and resume output from the requested point.

For seek-heavy playback, a disk-backed buffer or range-aware cache is more useful than retaining one giant sequential in-memory buffer. The source must support seeking or have a segmented format that allows the player to request the necessary region.

## 10.4 Gapless playback and crossfade

These are separate features:

- **Gapless:** The next track begins without an unintended silence gap. It requires the next source and decoder path to be ready before the current one ends, and compressed-format delay/padding must be handled correctly.
- **Crossfade:** The current and next tracks intentionally overlap. This usually requires two active decode paths and a mixer that ramps their gains over the overlap window.

GStreamer documents that gapless switching requires buffering the new file ahead of time and that the next URI should be supplied at an appropriate point before the previous file finishes. It also documents caveats around compressed-frame boundaries, priming/padding, and audio-device format changes. [GStreamer: Gapless playback design](https://gstreamer.freedesktop.org/documentation/additional/design/playback-gapless.html).

Do not implement crossfade by merely fading the UI artwork or changing the queue pointer. The audio must actually be mixed from two time-aligned decode paths.

---

# 11. Why Apple Music and Spotify feel smooth

The exact proprietary optimisations are not all public. However, the visible smoothness can be explained by a set of well-established engineering choices.

## 11.1 They do not make the UI wait for the network

- Search field changes are local and immediate.
- Debounce limits redundant requests.
- Results are rendered from metadata, with placeholders for artwork.
- Images are loaded independently.
- Long lists are virtualised so the UI only creates widgets for visible rows.
- Expensive detail pages are fetched when opened, not all at application startup.

GTK's `GtkListView`, for example, uses a factory to create rows for visible items in a dynamic list rather than requiring the application to instantiate an entire enormous list of widgets. [GTK4: GtkListView](https://docs.gtk.org/gtk4/class.ListView.html).

## 11.2 They avoid redundant catalog requests

Spotify explicitly recommends caching relatively stable track, album, and artist details, loading data when needed, reducing unnecessary requests, and spreading background requests rather than creating bursts. [Spotify: Rate limits](https://developer.spotify.com/business/documentation/web-api/concepts/rate-limits-business).

For a player, this means:

- Reuse metadata already fetched for search rows.
- Do not refetch the same album metadata when opening and closing the same album repeatedly.
- Coalesce duplicate requests from multiple UI components.
- Fetch only the relationships needed for the current page.
- Use pagination for long lists.

## 11.3 They prepare the next item before it is needed

Apple explicitly exposes `prepareToPlay()` and describes buffering the starting queue entry. Spotify's Web Playback SDK exposes next-track information in the current player's track window. These public surfaces are consistent with the general technique of preparing likely upcoming content. [Apple prepareToPlay](https://developer.apple.com/documentation/musickit/musicplayer/preparetoplay%28%29) · [Spotify Web Playback SDK](https://developer.spotify.com/personal/documentation/web-playback-sdk/reference).

A typical prefetch priority might be:

1. Current track's near-future audio window.
2. Next track's source metadata and first playable segment.
3. Next track's artwork.
4. One additional upcoming track's metadata only.
5. Everything else on demand.

Do not prefetch the entire queue's audio unless there is a specific offline-download feature or a strong reason to do so.

## 11.4 They separate UI updates from audio timing

The audio callback cannot wait for a GTK redraw, a database query, image decode, or network request. The UI observes playback state; it does not determine the audio clock.

The playback engine should publish compact state updates to the UI thread. The progress bar can interpolate between timestamp updates instead of asking the audio engine for position on every screen repaint.

## 11.5 They use bounded buffers and backpressure

Buffering is about holding enough data to absorb network variation without allowing unbounded memory growth. GStreamer describes low/high watermarks and buffering messages, and supports stream buffering in memory as well as disk-backed buffering modes. [GStreamer: Buffering](https://gstreamer.freedesktop.org/documentation/application-development/advanced/buffering.html).

A network stall should result in a controlled `Buffering` state, not an unbounded queue of downloaded objects or a blocked UI thread.

---

# 12. Recommended reference architecture for a C++/GTK4 desktop player

This section translates the concepts into a practical design for a desktop player that owns its local audio library and may query external metadata providers. It is not a proposal to extract or download protected Apple Music or Spotify streams. Use each commercial service's authorised playback mechanism and platform rules.

## 12.1 Main components

```mermaid
flowchart TB
    subgraph UI[GTK4 / libadwaita presentation]
      SV[Search view]
      RV[Result rows]
      AV[Album / artist views]
      QV[Queue view]
      NP[Now Playing]
    end

    subgraph APP[Application services]
      SC[SearchController]
      CR[CatalogRepository]
      MR[MetadataRepository]
      AR[ArtworkRepository]
      QS[QueueService]
      PC[PlaybackCoordinator]
      CM[CacheManager]
    end

    subgraph STORAGE[Persistent storage]
      DB[(SQLite metadata / queue DB)]
      AD[(Artwork disk cache)]
      SD[(Stream cache, if authorised)]
      LIB[(Local music files)]
    end

    subgraph AUDIO[Audio subsystem]
      GE[GStreamer player graph]
      BR[Bounded PCM ring / audio sink]
    end

    SV --> SC
    SC --> CR
    CR --> MR
    MR <--> DB
    RV --> AR
    AR <--> AD
    AV --> MR
    QV --> QS
    RV --> QS
    NP <--> PC
    QS --> PC
    PC --> CM
    CM <--> SD
    PC --> GE
    LIB --> GE
    GE --> BR
    PC --> NP
```

### SearchController

Responsibilities:

- Own query text, search type, market, and locale.
- Debounce keystrokes.
- Invalidate stale requests.
- Deduplicate in-flight requests.
- Publish search states to the UI.
- Never block the GTK main thread.

### CatalogRepository

Responsibilities:

- Hide provider-specific API details behind a stable interface.
- Convert Apple/Spotify/local-library responses into application resource models.
- Keep provider IDs and URIs intact.
- Handle rate limits, authentication, pagination, and provider errors.
- Avoid making the player engine depend on search API response formats.

### MetadataRepository

Responsibilities:

- Store track, album, artist, and relationship records in SQLite.
- Return cached metadata immediately when available.
- Refresh stale fields asynchronously.
- Keep provider-specific data separate from local-file tags.
- Preserve the original catalog identity when a playable alternate is selected.

### ArtworkRepository

Responsibilities:

- Resolve an artwork URL/variant for the requested display size.
- Return an in-memory cached bitmap immediately when possible.
- Otherwise load from disk or download asynchronously.
- Coalesce duplicate requests.
- Decode images off the GTK main thread.
- Enforce memory and disk budgets.

### QueueService

Responsibilities:

- Own queue ordering and entry identities.
- Implement Play Now, Play Next, Add to Queue, reorder, and remove.
- Keep history separately from the upcoming queue.
- Track shuffle/repeat semantics.
- Never own decoder or audio-buffer memory.

### PlaybackCoordinator

Responsibilities:

- Own the current track and transition state.
- Ask the resolver/source layer for a playable source.
- Coordinate the GStreamer pipeline.
- Request next-track prefetch.
- Handle seek, skip, pause, resume, stop, buffering, and end-of-track events.
- Publish one authoritative playback state to the UI.

### CacheManager

Responsibilities:

- Manage independent metadata, artwork, and authorised stream caches.
- Track cache size and last access.
- Pin active and imminent media blocks.
- Evict only blocks with no active reader/writer/pin.
- Keep offline downloads outside the normal stream-cache eviction pool.
- Run cleanup on a worker thread.

## 12.2 A useful playback state model

```cpp
enum class PlaybackStatus {
    Idle,
    Resolving,
    Preparing,
    Buffering,
    Playing,
    Paused,
    Seeking,
    Ended,
    Error
};

struct PlaybackSnapshot {
    PlaybackStatus status;
    std::optional<QueueEntry> current;
    std::chrono::milliseconds position;
    std::optional<std::chrono::milliseconds> duration;
    bool can_seek;
    bool shuffle_enabled;
    RepeatMode repeat_mode;
    std::optional<std::string> error_message;
};
```

The UI should render from a snapshot or observable state model. It should not inspect internal decoder pointers or own raw audio buffers.

## 12.3 A queue entry should not be an audio resource

Use a lightweight model:

```cpp
struct TrackRef {
    Provider provider;
    std::string provider_id;
    std::string provider_uri;
    std::optional<std::string> isrc;
};

struct QueueEntry {
    Uuid entry_id;
    TrackRef track;
    QueueOrigin origin;
    std::optional<double> start_seconds;
    std::optional<double> end_seconds;
};
```

When a queue entry becomes the next candidate, the PlaybackCoordinator asks a `PlaybackResolver` for an authorised source. For local files, that source can be a file URI. For a provider SDK, it should be the provider's supported playable reference/session—not a guessed or scraped media URL.

## 12.4 GStreamer pipeline recommendation

For a local/authorised source, a high-level `playbin3` path is a sensible initial design. It can handle automatic demuxer/decoder selection, extract tags, and provide network-buffering messages. If custom buffering is required, investigate `queue2` and its limits before building an entirely custom ring-buffer implementation.

A conceptual custom path could be:

```text
source
  → queue2 (bounded compressed-data buffering)
  → demux/parser
  → decoder
  → audioconvert
  → audioresample
  → volume / optional DSP
  → audio sink
```

If a visualizer is required, split a post-decode PCM branch with a `tee` and a separate queue so the visualization cannot block the audio-output branch. GStreamer documents the need for separate queues when a stream is split into branches. [GStreamer handy elements](https://gstreamer.freedesktop.org/documentation/tutorials/basic/handy-elements.html).

## 12.5 Threading rules

A robust desktop music player should have clear thread ownership:

| Thread/context | Allowed work | Avoid |
|---|---|---|
| GTK main thread | Widget updates, input handling, model notifications | Network, file hashing, large image decode, blocking database calls |
| Search/network workers | HTTP requests, JSON parsing, pagination, retry logic | Direct GTK widget mutation |
| Metadata worker | SQLite operations, tag parsing, file identity checks | Blocking the audio callback |
| Artwork worker | Image fetch/decode/resize, cache writes | Doing decode in row bind on the UI thread |
| Playback/control thread | GStreamer state changes, source resolution, transition coordination | Unbounded work in real-time audio callbacks |
| Audio streaming/callback path | Consume prepared PCM and keep output fed | Locks, allocations, logging, disk/network I/O |
| Cache cleanup worker | LRU bookkeeping, safe deletion, size accounting | Deleting pinned blocks or blocking the UI |

If a visualizer uses an SPSC ring, keep it downstream of the decoded audio tap and ensure the visualizer consumer can drop samples without blocking playback. The waveform is an observer of the audio pipeline, not a participant in the clock-critical path.

---

# 13. Concrete cache policy and example budgets

The values below are sensible starting points for a desktop player, not measured Apple or Spotify settings. Tune them with instrumentation and actual memory/storage behaviour.

| Resource | Initial target | Eviction rule |
|---|---:|---|
| Search results in RAM | Last 5–20 query pages | Expire by age or memory pressure |
| Metadata | SQLite persistent store | Refresh stale records; don't delete merely because playback ended |
| Artwork RAM | 32–128 MB | LRU, with currently visible artwork temporarily pinned |
| Artwork disk | 250 MB–1 GB | LRU by bytes; keep only needed image variants |
| Compressed stream RAM | A few to tens of MB | Pin current read window and immediate next-track prefetch |
| Compressed stream disk | Configurable, e.g. 0.5–2 GB | Priority-aware LRU; remove unpinned temporary blocks |
| PCM buffers | A few seconds per active decode path | Ring-buffer reuse; never grow without bound |
| Offline files | User-controlled | Explicit deletion only; separate quota and UI |

A queue of 100 entries should still be inexpensive if each entry is only a reference plus a few small fields. A single decoded PCM song can be larger than hundreds of metadata records. Spend engineering effort on bounded media buffers, not on aggressively deleting small metadata objects.

## 13.1 Prefetch policy

A practical default:

- Always maintain enough current-track compressed/PCM data to absorb normal short network variation.
- Prepare the next track when the current track is stable and the next item is known.
- Prefetch only the initial part of the next track, not its complete contents.
- Do not prefetch further tracks' audio until the next-track buffer is ready and spare bandwidth exists.
- Cancel or deprioritise prefetch when the user changes queue order, selects a different track, or seeks far away.
- On low storage or metered network, reduce speculative prefetch first—not the current playback buffer.

## 13.2 Cache eviction order

An eviction pass should be conceptually similar to:

```text
while cache_bytes > target_bytes:
    candidate = lowest_priority_unpinned_complete_block()
    if no candidate:
        stop; allow temporary overage rather than interrupt active playback
    delete(candidate)
```

A more complete priority score can include:

```text
priority =
    active_playback_pin
  + next_track_prefetch_pin
  + offline_download_pin
  + recency_score
  + replay_likelihood_score
```

Treat the offline pin as a separate storage class rather than just a very large numeric priority. That avoids accidentally deleting user-requested downloads during stream-cache pressure.

---

# 14. Failure cases and edge conditions

A player that works only on a fast network with a short queue will appear smooth in a demo and fail in normal use. Account for these cases from the start.

| Condition | Correct response |
|---|---|
| Search request for old query completes late | Ignore it using request generation identity |
| Same artwork requested by 20 visible rows | Coalesce into one in-flight fetch and share the result |
| Artwork URL changes | Use URL/version in cache key; do not show the wrong old cover indefinitely |
| Track exists but not playable in market | Show a clear unavailable state or use a provider-authorised relinked alternative |
| Subscription/entitlement expires during playback | Stop/refresh according to provider rules; do not assume the old source remains valid |
| Network drops during current track | Play from buffered blocks; enter Buffering when the read window is exhausted |
| Next-track prefetch fails | Keep current track playing; retry or fetch at transition time |
| User reorders queue during prefetch | Cancel or lower priority for the now-irrelevant candidate |
| User skips rapidly across tracks | Cancel obsolete resolutions and never let late completions switch playback back to an old song |
| Cache target is exceeded | Evict unpinned low-priority blocks in background |
| Cache block is partial/corrupt | Do not mark it valid; retry or delete it |
| App exits while a write is active | Use temporary files and atomic commit; recover incomplete writes at startup |
| Audio format changes between tracks | Coordinate device reconfiguration or use a stable conversion/mixing format |
| Crossfade is active | Keep both decoder paths pinned until the overlap completes |
| Previous is pressed repeatedly | Navigate history safely; do not free a source still being reused |
| Duplicate track appears twice in queue | Use unique queue-entry IDs so removal/reordering affects the intended occurrence |

---

# 15. Apple Music vs Spotify: what can be stated confidently

| Area | Apple Music | Spotify |
|---|---|---|
| Public catalog search | Apple Music API catalog search by storefront, term, and resource types | Web API `/search` by query, types, market, and pagination |
| Suggestions | Separate search suggestions and search hints endpoints | First-party search supports broad discovery; exact internal suggestion service is private |
| User library | Separate personal iCloud Music Library surface from global catalog | User library and catalog are separate API concepts |
| Search filters | Resource type, term, storefront, localization, pagination, top-results/suggestion APIs | Query filters include track, artist, album, year, genre, ISRC and tags where supported |
| Result metadata | Structured song/album/artist resources and artwork object | Track/album/artist objects with IDs, URIs, images, duration, external IDs, and availability metadata |
| Queue | MusicKit queue entries; current entry; insertions; lazy container queue initialisers | Public queue endpoint; player SDK exposes current and next tracks in track window |
| Preparation | MusicKit explicitly documents `prepareToPlay()` buffering the starting queue entry | Web Playback SDK exposes readiness and state; exact private prefetch implementation is not public |
| Player roles | SystemMusicPlayer and ApplicationMusicPlayer | Local Web Playback SDK player plus Spotify Connect/device playback controls |
| Stream technology publicly described | Apple documents HLS and FairPlay as platform delivery/protection technologies; exact Apple Music path remains partly private | Public docs do not disclose the production stream protocol/cache internals in enough detail to reconstruct them |
| Temporary audio cache | Apple documents system-created cached media for faster later access and storage-pressure cleanup | Spotify explicitly documents caching parts of music/podcasts to reduce playback lag and automatic cleanup |
| Offline storage | User can explicitly download Apple Music items for offline playback | User can explicitly download; iPhone downloads are documented as encrypted |
| Exact cache eviction algorithm | Not publicly specified | Not publicly specified |
| Exact chunk sizes and memory windows | Not publicly specified | Not publicly specified |

## 15.1 A caution about using their public APIs

The public Spotify Web API is a catalog and playback-control interface; it is not permission to retrieve raw Spotify audio. Spotify's platform documentation includes restrictions against downloading Spotify content or enabling stream ripping. [Spotify Get Track / platform policy notes](https://developer.spotify.com/personal/documentation/web-api/reference/get-track).

Likewise, Apple Music catalog metadata should not be confused with an unrestricted audio-file URL. For Apple Music playback, use the documented MusicKit/player integration and its entitlement/authorisation model. The documented MusicKit framework provides the model layer, playback support, and artwork UI support. [Apple MusicKit](https://developer.apple.com/documentation/musickit).

If the goal is a player for local files or content for which you own/hold playback rights, the cache and GStreamer recommendations in this document apply directly. If the goal is to integrate a commercial streaming service, follow that service's authorised SDK and platform terms rather than attempting to reuse its protected stream cache.

---

# 16. Implementation checklist

## Search

- [ ] Debounce query changes.
- [ ] Normalize query text without destroying meaningful characters.
- [ ] Include provider, market, locale, filters, and resource types in the cache key.
- [ ] Prevent stale responses from replacing current results.
- [ ] Deduplicate identical in-flight requests.
- [ ] Render metadata before artwork loads.
- [ ] Load only enough metadata for the current search/result surface.
- [ ] Paginate rather than fetching an entire catalogue at once.
- [ ] Handle offline, empty, error, rate-limit, and unavailable states.

## Metadata and artwork

- [ ] Use stable provider IDs, not title/artist strings, as primary identifiers.
- [ ] Model track, album, artist, artwork, and availability separately.
- [ ] Preserve original catalog identity separately from a resolved playable identity.
- [ ] Cache metadata persistently.
- [ ] Cache artwork by resource/version and requested dimensions.
- [ ] Coalesce duplicate artwork requests.
- [ ] Decode and resize artwork off the UI thread.

## Queue

- [ ] Give every queue entry its own unique ID.
- [ ] Keep upcoming queue, history, and current entry separate.
- [ ] Define Play Now, Play Next, and Add to Queue semantics.
- [ ] Make queue edits independent of decoder/cache ownership.
- [ ] Make shuffle and repeat rules explicit.
- [ ] Preserve duplicate occurrences of the same track correctly.

## Playback

- [ ] Keep a long-lived playback coordinator and audio-output path.
- [ ] Model Resolving, Preparing, Buffering, Playing, Paused, Seeking, Ended, and Error states.
- [ ] Resolve/authorise the source before asking the decoder to play it.
- [ ] Keep the current source's required buffers pinned.
- [ ] Prepare the next source before the current track ends when possible.
- [ ] Do not fetch/decode the entire queue.
- [ ] Keep UI progress updates separate from the audio clock.
- [ ] Support safe seek and rapid next/previous operations.
- [ ] Implement gapless/crossfade only after basic source transitions are reliable.

## Cache

- [ ] Separate query, metadata, artwork, stream, PCM, and offline-download caches.
- [ ] Use distinct keys for each resource type.
- [ ] Bound RAM and disk usage.
- [ ] Pin blocks that are being read or are imminently needed.
- [ ] Make only complete, validated blocks reusable.
- [ ] Evict unpinned low-priority blocks first.
- [ ] Never let ordinary LRU cleanup delete explicit offline downloads.
- [ ] Run cleanup on a background worker.
- [ ] Instrument cache hit rate, bytes fetched, buffer underruns, and eviction counts.

---

# 17. What to measure while tuning smoothness

Do not judge the cache only by its total size. Measure whether it is doing useful work.

| Metric | What it reveals |
|---|---|
| Search request latency | Time from completed debounce to response |
| Search cache hit rate | Whether repeated queries reuse results |
| Stale-response discard count | How often request ordering protection is needed |
| Artwork cache hit rate | Whether scrolling/searching repeats image work |
| Time to first audio | User-perceived delay after Play |
| Rebuffer count and total buffering time | Network/cache starvation |
| Next-track preparation success | Whether prefetch is ready before transition |
| Cache hit rate for stream blocks | Whether recently used bytes are reused |
| Bytes downloaded per listened minute | Whether cache/prefetch policy wastes bandwidth |
| Cache eviction rate | Whether the budget is too small or prefetch too aggressive |
| Audio underruns | Whether the pipeline or output path is being starved |
| UI frame time during playback | Whether artwork, search, or list updates interfere with rendering |
| Audio-thread deadline misses | Whether the real-time path is doing too much work |

The highest-value user-facing metrics are usually time-to-first-audio, buffering interruptions, and audible gaps between tracks. A large cache with poor prefetch scheduling can be worse than a smaller cache with correct pinning and prioritisation.

---

# 18. Final design principles

1. **Search metadata first; resolve audio only after a playback decision.**
2. **Treat metadata, artwork, audio blocks, PCM, and offline files as separate resource types.**
3. **Keep queue entries lightweight and stable.**
4. **Keep a small playback window, not the entire queue, prepared.**
5. **Pin active audio data; evict only after all active readers have released it.**
6. **Release old PCM promptly, but let compressed disk-cache blocks age out according to policy.**
7. **Do not delete metadata or history merely because a song has finished.**
8. **Use the next-track prefetch window to hide network and decoder startup latency.**
9. **Keep all network, image, database, and cache-cleanup work off the UI and real-time audio paths.**
10. **Make the audio engine the authority for playback timing; make the UI an observer and controller.**
11. **Separate temporary cache from user-requested offline storage.**
12. **Treat undocumented Apple/Spotify internals as unknown. Reproduce the architecture's observable benefits, not imagined private implementation details.**

The smoothness of a modern music player does not come from keeping every song loaded. It comes from knowing exactly which small pieces of information and media must be ready *now*, which should be prepared *next*, which can be reused later, and which can safely be discarded.

---

# Sources and further reading

## Apple

- [Apple Music API overview](https://developer.apple.com/documentation/applemusicapi)
- [Search for Catalog Resources](https://developer.apple.com/documentation/applemusicapi/search-for-catalog-resources-%28by-type%29)
- [Get Catalog Search Suggestions](https://developer.apple.com/documentation/applemusicapi/get-catalog-search-suggesions)
- [Get Catalog Search Hints](https://developer.apple.com/documentation/applemusicapi/get-catalog-search-hints)
- [Songs.Attributes](https://developer.apple.com/documentation/applemusicapi/songs/attributes-data.dictionary)
- [MusicKit](https://developer.apple.com/documentation/musickit)
- [MusicPlayer.Queue](https://developer.apple.com/documentation/musickit/musicplayer/queue)
- [MusicPlayer.Queue.Entry](https://developer.apple.com/documentation/musickit/musicplayer/queue/entry)
- [MusicPlayer.prepareToPlay()](https://developer.apple.com/documentation/musickit/musicplayer/preparetoplay%28%29)
- [SystemMusicPlayer](https://developer.apple.com/documentation/musickit/systemmusicplayer)
- [Artwork](https://developer.apple.com/documentation/musickit/artwork)
- [WWDC26: Integrate MusicKit into your app](https://developer.apple.com/videos/play/wwdc2026/254/)
- [HTTP Live Streaming](https://developer.apple.com/documentation/http-live-streaming)
- [FairPlay Streaming](https://developer.apple.com/streaming/fps/)
- [Apple Support: Download music from Apple Music](https://support.apple.com/en-in/118288)
- [Apple Support: Check iPhone/iPad storage and cached files](https://support.apple.com/en-la/108429)

## Spotify

- [Search for Item](https://developer.spotify.com/personal/documentation/web-api/reference/search)
- [Search and browse the catalog tutorial](https://developer.spotify.com/personal/documentation/web-api/tutorials/search-catalog)
- [Spotify Support: Search](https://support.spotify.com/us/article/search/)
- [Spotify Support: Storage information](https://support.spotify.com/dj-en/article/storage-information/)
- [Spotify: Rate limits and avoiding unnecessary requests](https://developer.spotify.com/business/documentation/web-api/concepts/rate-limits-business)
- [Spotify: Get Track](https://developer.spotify.com/personal/documentation/web-api/reference/get-track)
- [Spotify: Track Relinking](https://developer.spotify.com/business/documentation/web-api/concepts/track-relinking)
- [Spotify: Get Queue](https://developer.spotify.com/personal/documentation/web-api/reference/get-queue)
- [Spotify: Get Playback State](https://developer.spotify.com/personal/documentation/web-api/reference/get-information-about-the-users-current-playback)
- [Spotify Web Playback SDK reference](https://developer.spotify.com/personal/documentation/web-playback-sdk/reference)
- [Spotify: Skip to Next](https://developer.spotify.com/personal/documentation/web-api/reference/skip-users-playback-to-next-track)
- [Spotify: Skip to Previous](https://developer.spotify.com/personal/documentation/web-api/reference/skip-users-playback-to-previous-track)

## GStreamer and GTK

- [GStreamer playbin3](https://gstreamer.freedesktop.org/documentation/playback/playbin3.html)
- [GStreamer queue2](https://gstreamer.freedesktop.org/documentation/coreelements/queue2.html)
- [GStreamer buffering](https://gstreamer.freedesktop.org/documentation/application-development/advanced/buffering.html)
- [GStreamer gapless and instant URI switching](https://gstreamer.freedesktop.org/documentation/additional/design/playback-gapless.html)
- [GStreamer handy elements: queue, queue2, tee](https://gstreamer.freedesktop.org/documentation/tutorials/basic/handy-elements.html)
- [GTK4 GtkListView](https://docs.gtk.org/gtk4/class.ListView.html)

