import QtQuick

FocusScope {
    id: playerRoot

    property var navParams: ({})

    signal navigateTo(string path, var params)
    signal goBack()
    // Emitted when autoplay advances in place, so Root can repoint the BACK
    // target to the now-playing episode's detail instead of the original one.
    signal updateBackItem(var item)

    property string streamUrl:    navParams.streamUrl    || ""
    property string plexToken:    navParams.plexToken    || ""
    property string ratingKey:    navParams.ratingKey    || ""
    property string partKey:      navParams.partKey      || ""
    property string partId:       navParams.partId       || ""
    property string sessionId:    navParams.sessionId    || ""
    property int    viewOffset:   navParams.viewOffset   || 0
    property string itemTitle:    navParams.title        || ""
    // Episode context for the OSC's now-playing title (see osdTitle()).
    property string itemType:     navParams.type             || ""
    property string showTitle:    navParams.grandparentTitle || ""
    property int    seasonNum:    navParams.parentIndex      || 0
    property int    episodeNum:   navParams.index            || 0
    property var    audioStreams:     navParams.audioStreams     || []
    property var    subtitleStreams:  navParams.subtitleStreams  || []
    property int    audioIdx:    0
    property int    subtitleIdx: 0
    property bool   isTranscoding:    navParams.isTranscoding    || false
    property var    imageSubtitleIds: navParams.imageSubtitleIds || []
    property string selectedAudioId:    navParams.selectedAudioId    || ""
    property string selectedSubtitleId: navParams.selectedSubtitleId || "0"
    // Extras pass false: "next episode" has no meaning for a trailer/clip, so a
    // natural end must return to the Extras list instead of probing for one.
    property bool   allowAutoplay:      navParams.allowAutoplay !== false
    // False when this playback session must not write anything back to Plex.
    // Shuffle-mode NFC cards play as a jukebox: no timeline is reported, so the
    // show's watched state, Continue Watching and on-deck are all left alone.
    // Progress reporting is entirely client-side (the two update_timeline calls
    // below are the only ones), so suppressing them is sufficient — nothing
    // server-side marks an item watched. It also gates the per-part audio and
    // subtitle selections persisted on autoplay (see advanceToEpisode).
    property bool   trackProgress:      navParams.trackProgress !== false
    // Show/season ratingKey a shuffle card draws its episodes from; empty for
    // every other kind of playback, which advances sequentially.
    property string shuffleScope:       navParams.shuffleScope || ""
    // PLAY ALL / SHUFFLE over a playlist or collection: the ordered ratingKeys of
    // everything still to play, and where in them the current item sits. Empty for
    // every other kind of playback. A queue advances unconditionally — the user
    // asked for the whole set — so it is checked ahead of autoplayNext, and
    // QueuePlay.qml passes allowAutoplay: false to keep the two from racing.
    property var    queue:              navParams.queue || []
    property int    queueIndex:         navParams.queueIndex || 0

    property bool stoppedReported:    false
    property bool playbackStarted:    false
    property bool overlayVisible:     false
    property int  choiceIndex:        0
    property string resumeSetting:    "ask"
    property bool pendingRetryTranscode: false

    // Autoplay-next-episode. When enabled, a natural end-of-file advances to the
    // next episode in the same season, carrying over the audio/subtitle language.
    property bool   autoplayNext:       false
    property bool   pendingNextEpisode: false
    property string carryAudioLang:     ""        // language code of the chosen audio track
    property string carrySubLang:       "__off__" // language code, or "__off__" when subtitles are off

    property int lastKnownPositionMs: 0
    property int lastKnownDurationMs: 0

    // Intro/credits skip. markers come from buildItemDetail ({type, startMs,
    // endMs}); skipMode is "off", "auto" or "button", resolved once by
    // resolveSkipMode. activeMarkerIdx is the marker the playhead is inside (-1
    // for none). skippedMarkers records markers already auto-skipped by index, so
    // rewinding into one plays it instead of skipping again — per marker rather
    // than per type because an episode can carry more than one credits marker.
    property var    markers:          navParams.markers || []
    property string skipMode:         "off"
    property int    activeMarkerIdx:  -1
    property var    skippedMarkers:   ({})
    property bool   skipPromptShown:  false

    focus: true

    Keys.onPressed: function(event) {
        if (overlayVisible) {
            if (event.key === Qt.Key_Escape || event.key === Qt.Key_Backspace || event.key === Qt.Key_Back) {
                goBack()
                event.accepted = true
            } else if (event.key === Qt.Key_Up) {
                choiceIndex = 0
                event.accepted = true
            } else if (event.key === Qt.Key_Down) {
                choiceIndex = 1
                event.accepted = true
            } else if (event.key === Qt.Key_Return || event.key === Qt.Key_Enter) {
                overlayVisible = false
                if (choiceIndex === 0) {
                    beginPlayback(viewOffset)
                } else {
                    startFromBeginning()
                }
                event.accepted = true
            }
        } else {
            if (event.key === Qt.Key_Escape || event.key === Qt.Key_Back) {
                mpvController.sendKey("ESC")
                event.accepted = true
            } else if (event.key === Qt.Key_Backspace) {
                mpvController.sendKey("BS")
                event.accepted = true
            } else if (event.key === Qt.Key_Up) {
                mpvController.sendKey("UP")
                event.accepted = true
            } else if (event.key === Qt.Key_Down) {
                mpvController.sendKey("DOWN")
                event.accepted = true
            } else if (event.key === Qt.Key_Left) {
                mpvController.sendKey("LEFT")
                event.accepted = true
            } else if (event.key === Qt.Key_Right) {
                mpvController.sendKey("RIGHT")
                event.accepted = true
            } else if (event.key === Qt.Key_Space) {
                mpvController.sendKey("SPACE")
                event.accepted = true
            } else if (event.key === Qt.Key_Return || event.key === Qt.Key_Enter) {
                mpvController.sendKey("ENTER")
                event.accepted = true
            }
        }
    }

    function newSessionId() {
        var chars = "ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789"
        var id = ""
        for (var i = 0; i < 12; i++) id += chars[Math.floor(Math.random() * chars.length)]
        return id
    }

    // Report the final "stopped" timeline for the current episode exactly once.
    // The fallback position/duration are used only when no live value is known.
    function reportStopped(finalPositionMs, finalDurationMs) {
        if (stoppedReported) return
        stoppedReported = true
        if (!trackProgress) return
        var pos = lastKnownPositionMs || finalPositionMs
        var dur = lastKnownDurationMs || finalDurationMs
        plexBackend.update_timeline(ratingKey, partKey, "stopped", pos, dur)
    }

    function stopPlayback() {
        reportStopped(mpvController.position, mpvController.duration)
        mpvController.stop()
    }

    function initStreamIndices() {
        var selAudio = navParams.selectedAudioId    || ""
        var selSub   = navParams.selectedSubtitleId || "0"
        for (var i = 0; i < audioStreams.length; i++) {
            if (audioStreams[i].id === selAudio) { audioIdx = i; break }
        }
        for (var j = 0; j < subtitleStreams.length; j++) {
            if (subtitleStreams[j].id === selSub) { subtitleIdx = j; break }
        }
        captureCarryLanguages()
    }

    // Record the language of the current audio/subtitle selection so the next
    // episode (which has different per-file stream IDs) can be matched by language.
    function captureCarryLanguages() {
        var a = audioStreams[audioIdx]
        carryAudioLang = (a && a.language) ? a.language : ""
        // subtitleIdx 0 is the synthetic "OFF" entry — preserve "off" deliberately.
        var s = subtitleStreams[subtitleIdx]
        carrySubLang = (subtitleIdx === 0 || !s) ? "__off__" : (s.language || "")
    }

    // Select audioIdx/subtitleIdx on the current stream lists to match the carried
    // languages. Falls back to the first audio track / subtitles-off when no match.
    function applyCarryLanguages() {
        audioIdx = 0
        for (var i = 0; i < audioStreams.length; i++) {
            if (carryAudioLang && audioStreams[i].language === carryAudioLang) { audioIdx = i; break }
        }
        subtitleIdx = 0
        if (carrySubLang !== "__off__" && carrySubLang !== "") {
            for (var j = 1; j < subtitleStreams.length; j++) {
                if (subtitleStreams[j].language === carrySubLang) { subtitleIdx = j; break }
            }
        }
    }

    function buildSubArgs() {
        var allSubUrls = []
        for (var i = 1; i < subtitleStreams.length; i++) {
            if (subtitleStreams[i] && subtitleStreams[i].subUrl)
                allSubUrls.push(subtitleStreams[i].subUrl)
        }
        var selectedSub = subtitleIdx > 0 ? subtitleStreams[subtitleIdx] : null
        var selectedSubUrl = selectedSub ? (selectedSub.subUrl || "") : ""
        if (selectedSubUrl && allSubUrls.length > 1) {
            allSubUrls = allSubUrls.filter(function(u) { return u !== selectedSubUrl })
            allSubUrls.unshift(selectedSubUrl)
        }
        var subTrack
        if (subtitleIdx === 0)
            subTrack = -1
        else if (selectedSubUrl)
            subTrack = 0
        else
            subTrack = subtitleIdx
        return { urls: allSubUrls, track: subTrack }
    }

    // Starting mpv runs synchronously and, on the Pi, immediately switches VT
    // (suspending Qt's render thread) before the LOADING frame can paint. Defer
    // the launch one tick so the loading indicator is rendered first — mirroring
    // the async transcode path, which already yields to the event loop. Without
    // this, RESUME/direct-play show no loading screen on the Pi.
    Timer {
        id: startTimer
        interval: 50
        repeat: false
        property int pendingOffset: 0
        onTriggered: doStartPlayback(pendingOffset)
    }

    function beginPlayback(offsetMs) {
        startTimer.pendingOffset = offsetMs
        startTimer.restart()
    }

    // Now-playing title for mpv's OSC: "SHOW\nS1E2 - EPISODE" for an episode
    // (two lines), the item's own title otherwise.
    function osdTitle() {
        if (itemType === "episode" && showTitle !== "")
            return showTitle + "\n" + "S" + seasonNum + "E" + episodeNum + " - " + itemTitle
        return itemTitle
    }

    function doStartPlayback(offsetMs) {
        if (isTranscoding) {
            // Transcode covers the full timeline (requested at offset 0), so seek mpv
            // to the resume point. This keeps everything before offsetMs seekable, so
            // the user can rewind past the resume point.
            mpvController.loadAndPlay(streamUrl, offsetMs / 1000.0, 0, -1, [], [], false, -1, 0.0, plexToken,
                                      false, "", false, [], 0.0, false, [], "", [], [osdTitle()])
        } else {
            var sub = buildSubArgs()
            mpvController.loadAndPlay(streamUrl, offsetMs / 1000.0,
                                       audioIdx + 1, sub.track, sub.urls, [], false, -1, 0.0, plexToken,
                                       false, "", false, [], 0.0, false, [], "", [], [osdTitle()])
        }
    }

    function startFromBeginning() {
        // Transcode already starts at 0, so both paths simply play from the start.
        // Use beginPlayback so the loading indicator shows while mpv spins up.
        beginPlayback(0)
    }

    function formatTime(ms) {
        var s = Math.floor(ms / 1000)
        var h = Math.floor(s / 3600)
        var m = Math.floor((s % 3600) / 60)
        var sec = s % 60
        if (h > 0)
            return h + ":" + (m < 10 ? "0" : "") + m + ":" + (sec < 10 ? "0" : "") + sec
        return m + ":" + (sec < 10 ? "0" : "") + sec
    }

    // Resolve the skip mode from the skip_credits setting; it applies to intro
    // and credits markers alike. Nothing applies without Plex Pass on the
    // signed-in account: module settings are shared by every profile and outlive
    // a lapsed subscription, so the stored value alone isn't enough (see
    // PlexBackend::has_plex_pass).
    function resolveSkipMode() {
        skipMode = plexBackend.has_plex_pass()
                 ? (appCore.get_setting(moduleRoot.moduleId, "skip_credits") || "off")
                 : "off"
    }

    function findActiveMarker(ms) {
        for (var i = 0; i < markers.length; i++) {
            if (ms >= markers[i].startMs && ms < markers[i].endMs) return i
        }
        return -1
    }

    // Called on every position update while there are markers. Acts only when the
    // playhead crosses into or out of a marker.
    function trackMarkers(ms) {
        var idx = findActiveMarker(ms)
        if (idx === activeMarkerIdx) return
        activeMarkerIdx = idx

        var mode = "off"
        if (idx >= 0) {
            mode = skipMode
            if (mode === "auto" && skippedMarkers[idx]) mode = "off"
        }

        if (mode === "auto") {
            markSkipped(idx)
            // Skipping the final credits seeks to (about) the end of the file,
            // which lands on the ordinary EOF path — autoplay / queue advance.
            mpvController.seekTo(markers[idx].endMs)
        }

        var wantPrompt = (mode === "button")
        if (wantPrompt && !skipPromptShown)      mpvController.showOsdSkipPrompt()
        else if (!wantPrompt && skipPromptShown) mpvController.clearOsdPrompt()
        skipPromptShown = wantPrompt
    }

    function markSkipped(idx) {
        var s = Object.assign({}, skippedMarkers)
        s[idx] = true
        skippedMarkers = s
    }

    Connections {
        target: plexBackend
        function onErrorOccurred(msg) { console.log("[Player] Backend error: " + msg) }
        function onStreamUrlReady(url, plexToken) {
            if (pendingNextEpisode) {
                // Stream URL for the auto-advanced next episode just arrived.
                pendingNextEpisode = false
                playerRoot.streamUrl = url
                playerRoot.plexToken = plexToken
                doStartPlayback(0)
                return
            }
            if (pendingRetryTranscode) {
                pendingRetryTranscode = false
                isTranscoding = true
                // Fallback transcode was requested at offset 0 (full timeline), so seek
                // mpv to the resume point — keeps everything before it seekable.
                var sub = buildSubArgs()
                mpvController.loadAndPlay(url, viewOffset / 1000.0, audioIdx + 1, sub.track, sub.urls, [], false, -1, 0.0, plexToken,
                                          false, "", false, [], 0.0, false, [], "", [], [osdTitle()])
                return
            }
        }

        function onNextEpisodeReady(detail) {
            if (!pendingNextEpisode) return
            // Empty detail → no next episode in the season (or a lookup failure).
            // Fall back to the standard behavior: return to the detail view.
            if (!detail || !detail.ratingKey) {
                // Inside a queue an unplayable entry is skipped instead: one bad
                // item must not end a playlist the user asked to play in full.
                if (playerRoot.requestNextQueueItem()) return
                pendingNextEpisode = false
                goBack()
                return
            }
            playerRoot.advanceToEpisode(detail)
        }
    }

    // Ask the backend for the next item of the queue, if there is one. Reports
    // through nextEpisodeReady, so the advance is the same code path as autoplay.
    // Returns false when there is no queue or it is exhausted.
    function requestNextQueueItem() {
        if (queue.length === 0 || queueIndex + 1 >= queue.length) return false
        queueIndex++
        pendingNextEpisode = true
        plexBackend.load_queue_item(queue[queueIndex])
        return true
    }

    // Swap the player's context to the next episode in place (no navigation) and
    // begin playing it from the beginning, carrying over the track languages.
    function advanceToEpisode(detail) {
        ratingKey   = detail.ratingKey
        partKey     = detail.partKey      || ""
        partId      = detail.partId       || ""
        itemTitle   = detail.title        || ""
        itemType    = detail.type             || ""
        showTitle   = detail.grandparentTitle || ""
        seasonNum   = detail.parentIndex      || 0
        episodeNum  = detail.index            || 0
        audioStreams    = detail.audioStreams    || []
        subtitleStreams = detail.subtitleStreams || []
        isTranscoding   = detail.forceTranscode  || false

        // Recompute the image-subtitle IDs for THIS episode (stream IDs are
        // per-file), mirroring Item.qml's build before the initial hand-off.
        var imageSubs = []
        for (var k = 0; k < subtitleStreams.length; k++) {
            if (subtitleStreams[k] && subtitleStreams[k].imageSubtitle)
                imageSubs.push(subtitleStreams[k].id)
        }
        imageSubtitleIds = imageSubs

        // Fresh-start state for the new episode.
        viewOffset           = 0
        stoppedReported      = false
        lastKnownPositionMs  = 0
        lastKnownDurationMs  = 0
        sessionId            = newSessionId()
        // This episode's markers; the per-marker skip state belonged to the last
        // one. (The OSD's own SKIP state went with the previous mpv process.)
        markers              = detail.markers || []
        skippedMarkers       = ({})

        // Repoint the BACK target so exiting returns to THIS episode's detail
        // screen, not the one we auto-advanced from. Item.qml reloads from
        // item.ratingKey, so a minimal item carrying the new keys suffices.
        // A queue was launched with replaceWith, so the stack top is the list the
        // queue came from — leave it pointing at the list. Same for a shuffle,
        // whose stack top is the show or season being shuffled: repointing it at
        // an episode would leave a show detail screen rendering an episode.
        if (queue.length === 0 && shuffleScope === "") updateBackItem({
            ratingKey: detail.ratingKey,
            type: detail.type || "episode",
            title: detail.title || "",
            grandparentTitle: detail.grandparentTitle || "",
            parentIndex: detail.parentIndex,
            index: detail.index
        })

        // Match the carried languages onto this episode's stream lists, then
        // remember the resulting selection for the episode after this one.
        applyCarryLanguages()
        var audioId = (audioStreams[audioIdx] && audioStreams[audioIdx].id) ? audioStreams[audioIdx].id : ""
        var subId   = (subtitleStreams[subtitleIdx] && subtitleStreams[subtitleIdx].id) ? subtitleStreams[subtitleIdx].id : "0"
        selectedAudioId    = audioId
        selectedSubtitleId = subId
        captureCarryLanguages()

        // Persist the chosen tracks to Plex, so the next play of this episode
        // anywhere remembers them (mirrors Item.qml's behavior before playback).
        // Skipped when this session doesn't write back to Plex: CardPlay.qml
        // skips the same call for a card's first episode, and the languages
        // carried onto a shuffled episode are a match, not a user choice — the
        // transcode gets its stream IDs from request_transcode's query either way.
        if (trackProgress && partId) {
            if (audioId) plexBackend.set_audio_stream(audioId, partId)
            plexBackend.set_subtitle_stream(subId, partId)
        }

        // Both paths resolve through onStreamUrlReady, which checks this flag.
        // build_stream_url emits synchronously, so the flag must be set first.
        pendingNextEpisode = true
        if (isTranscoding) {
            plexBackend.request_transcode(ratingKey, partKey, sessionId, audioId, subId, 0)
        } else {
            plexBackend.build_stream_url(ratingKey, partKey, sessionId)
        }
    }

    Connections {
        target: mpvController

        function onPositionChanged(ms) {
            if (ms > 0) {
                playerRoot.lastKnownPositionMs = ms
                // First position update means mpv is up and playing — drop the
                // loading indicator (mpv's own window now covers the screen).
                playerRoot.playbackStarted = true
                if (playerRoot.markers.length > 0) playerRoot.trackMarkers(ms)
            }
        }
        function onDurationChanged(ms) {
            if (ms > 0) playerRoot.lastKnownDurationMs = ms
        }

        // SKIP pressed in the OSD (mpv-osc.lua → MpvController::skipRequested).
        function onSkipRequested() {
            var idx = playerRoot.activeMarkerIdx
            if (idx < 0) return
            playerRoot.markSkipped(idx)
            mpvController.seekTo(playerRoot.markers[idx].endMs)
            mpvController.clearOsdPrompt()
            playerRoot.skipPromptShown = false
        }

        function onPlaybackEnded(finalPositionMs, finalDurationMs, reason) {
            // mpv has exited and taken its OSD state with it. Reset ours so the
            // next launch (transcode retry or the next episode) starts clean.
            playerRoot.activeMarkerIdx = -1
            playerRoot.skipPromptShown = false

            if (reason === "failed") {
                if (!isTranscoding) {
                    // Direct play failed (e.g. HTTP 500 from PMS on WAN). Retry
                    // transparently with transcoding at the same resume offset.
                    pendingRetryTranscode = true
                    plexBackend.request_transcode(ratingKey, partKey, sessionId,
                                                  selectedAudioId, selectedSubtitleId,
                                                  0)
                } else {
                    goBack()
                }
                return
            }

            // Both a natural end ("eof") and a user quit ("stopped") mark the item
            // stopped in Plex. A natural end only *attempts* to auto-advance, and
            // only when the user has autoplay enabled — and even then it's just a
            // request: load_next_episode returns an empty detail when there is no
            // next episode (a movie, or the last episode of a season), in which case
            // onNextEpisodeReady falls back to goBack(). Everything else returns to
            // the detail view here.
            reportStopped(finalPositionMs, finalDurationMs)
            if (reason === "eof" && queue.length > 0) {
                // A queue advances regardless of the autoplay setting: playing the
                // whole set is what the user selected. Exhausted → back to the list.
                if (requestNextQueueItem()) return
                goBack()
                return
            }
            if (reason === "eof" && autoplayNext) {
                pendingNextEpisode = true
                // Same advance machinery either way — only the source of the next
                // episode differs, and both report through nextEpisodeReady.
                if (shuffleScope !== "")
                    plexBackend.load_random_episode(shuffleScope)
                else
                    plexBackend.load_next_episode(ratingKey)
                return
            }
            goBack()
        }
    }

    Timer {
        interval: 10000
        repeat:   true
        running:  true
        onTriggered: {
            if (trackProgress && mpvController.position > 0)
                plexBackend.update_timeline(ratingKey, partKey, "playing",
                                            mpvController.position, mpvController.duration)
        }
    }

    Component.onCompleted: {
        initStreamIndices()
        if (streamUrl === "") return
        resumeSetting = appCore.get_setting(moduleRoot.moduleId, "resume_playback") || "ask"
        // Match ModuleSettings.qml's reading of a toggle: stored as a real bool
        // once the user touches it, but accept the legacy "ON" string too.
        var autoplayRaw = appCore.get_setting(moduleRoot.moduleId, "autoplay_next_episode")
        autoplayNext  = allowAutoplay && (autoplayRaw === true || autoplayRaw === "ON")
        resolveSkipMode()

        if (resumeSetting === "ask" && viewOffset > 0) {
            overlayVisible = true
        } else {
            beginPlayback(viewOffset)
        }
    }

    Rectangle {
        anchors.fill: parent
        color: "black"

        // Shown while mpv launches and buffers the stream (before its window
        // takes over). Hidden once the first position update arrives, or while
        // the resume prompt is up.
        Text {
            text: "LOADING..."
            // White to match mpv's own overlay text color.
            color: "white"
            font.family: root.globalFont
            anchors.centerIn: parent
            font.pixelSize: root.sh * 0.05 //24
            visible: streamUrl !== "" && !overlayVisible && !playbackStarted
        }
    }

    Rectangle {
        anchors.fill: parent
        color: root.surfaceColor
        visible: overlayVisible

        Rectangle {
            id: dialogRect
            color: root.surfaceColor
            anchors.centerIn: parent
            width: root.sw * 0.76875
            height: root.sh * 0.2833333

            Column {
                id: dialogColumn
                anchors.fill: parent
                spacing: root.sh * 0.05

                Text {
                    text: "RESUME PLAYBACK?"
                    color: root.secondaryColor
                    font.family: root.globalFont
                    font.pixelSize: root.sh * 0.0333333
                    anchors.horizontalCenter: parent.horizontalCenter
                }

                Column {
                    Repeater {
                        model: [
                            "Resume from " + formatTime(viewOffset),
                            "Start from the beginning"
                        ]
                        delegate: Item {
                            width: dialogColumn.width
                            height: root.sh * 0.0583333

                            Rectangle {
                                anchors.fill: delegateText
                                color: root.accentColor
                                visible: index === choiceIndex
                            }

                            Text {
                                id: delegateText
                                anchors.verticalCenter: parent.verticalCenter
                                anchors.horizontalCenter: parent.horizontalCenter
                                text: modelData
                                color: index === choiceIndex ? root.surfaceColor : root.primaryColor
                                font.family: root.globalFont
                                font.capitalization: Font.AllUppercase
                                topPadding: root.sh * 0.0041667
                                leftPadding: root.sw * 0.009375
                                rightPadding: root.sw * 0.009375
                                bottomPadding: root.sh * 0.00625
                                font.pixelSize: root.sh * 0.0416667
                            }
                        }
                    }
                }

                Text {
                    text: root.hints.back + ":BACK " + root.hints.navigate + ":NAVIGATE " + root.hints.select + ":SELECT"
                    color: root.tertiaryColor
                    font.family: root.globalFont
                    font.pixelSize: root.sh * 0.0333333
                    anchors.horizontalCenter: parent.horizontalCenter
                }
            }
        }
    }
}
