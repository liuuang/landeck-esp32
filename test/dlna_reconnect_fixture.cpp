#include "gena_subscription.h"

#include <algorithm>
#include <atomic>
#include <cassert>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <iterator>
#include <map>
#include <string>
#include <utility>
#include <vector>

#ifdef _WIN32
#define strncasecmp _strnicmp
#else
#include <strings.h>
#endif

#define LOGD(...)
#define LOGV(...)
#define LOGW(...)
#define PROGMEM
#define snprintf_P std::snprintf

using std::max;
using std::min;

static uint64_t clockMs = 100;
static uint32_t millis() { return static_cast<uint32_t>(clockMs); }
static int64_t esp_timer_get_time() { return static_cast<int64_t>(clockMs * 1000); }
static uint32_t randomValue = 0;
static uint32_t esp_random() { return randomValue; }

class String : public std::string {
public:
  using std::string::string;
  using std::string::operator=;
  explicit String(unsigned long long value) : std::string(std::to_string(value)) {}
  String(std::string value) : std::string(std::move(value)) {}

  bool isEmpty() const { return empty(); }
  int indexOf(const char* value, size_t start = 0) const { return static_cast<int>(find(value, start)); }
  int indexOf(char value, size_t start = 0) const { return static_cast<int>(find(value, start)); }
  int lastIndexOf(char value) const { return static_cast<int>(rfind(value)); }
  void remove(size_t start) { erase(start); }
  bool startsWith(const char* value) const { return find(value) == 0; }
  bool endsWith(const char* value) const { return !empty() && back() == *value; }
  bool reserve(size_t bytes) {
    std::string::reserve(bytes);
    return true;
  }
  bool concat(char value) {
    push_back(value);
    return true;
  }
  bool concat(const char* value, size_t length) {
    append(value, length);
    return true;
  }
  bool concat(const String& value) {
    append(value);
    return true;
  }
  bool equalsIgnoreCase(const String& value) const {
    return length() == value.length() && strncasecmp(c_str(), value.c_str(), length()) == 0;
  }
  long toInt() const { return std::strtol(c_str(), nullptr, 10); }
  String substring(size_t start, size_t end = npos) const {
    return substr(start, end == npos ? npos : end - start);
  }
  void trim() {
    const size_t start = find_first_not_of(" \r\n\t");
    if (start == npos) clear();
    else *this = substr(start, find_last_not_of(" \r\n\t") - start + 1);
  }
  void replace(const char* from, const char* to) {
    for (size_t start = find(from); start != npos; start = find(from, start + std::strlen(to))) {
      std::string::replace(start, std::strlen(from), to);
    }
  }
};

namespace MusicPlaylist {
struct Track { String uri, title; };
using Tracks = std::vector<Track>;
constexpr size_t MaxBytes = 32 * 1024;
constexpr size_t MaxTracks = 128;
constexpr size_t MaxUriBytes = 1013;
enum class Result { Ok, Empty, Invalid, TooLarge, Hls, Unreachable };
#include "music_playlist_parse.inc"
static Tracks suppliedTracks;
static Result suppliedResult = Result::Ok;
static unsigned fetchCount = 0;

static Result fetch(const String&, Tracks& out, uint32_t = 0,
                    const std::atomic<bool>& = std::atomic<bool>{false}) {
  ++fetchCount;
  out = suppliedTracks;
  return suppliedResult;
}

}

static constexpr int pdPASS = 1;
struct PendingTask { void (*run)(void*); void* arg; };
static std::vector<PendingTask> pendingTasks;

static int xTaskCreate(void (*task)(void*), const char*, unsigned, void* arg, int, void*) {
  pendingTasks.push_back({task, arg});
  return pdPASS;
}

static void vTaskDelete(void*) {}

static void finishPlaylistTask(size_t index = 0) {
  assert(index < pendingTasks.size());
  const auto task = pendingTasks[index];
  pendingTasks.erase(pendingTasks.begin() + index);
  task.run(task.arg);
}

struct IPAddress {
  uint32_t value = 0;
  IPAddress() = default;
  IPAddress(uint8_t a, uint8_t b, uint8_t c, uint8_t d)
      : value(uint32_t(a) << 24 | uint32_t(b) << 16 | uint32_t(c) << 8 | d) {}
  bool operator==(const IPAddress& other) const { return value == other.value; }
  bool operator!=(const IPAddress& other) const { return !(*this == other); }
  String toString() const {
    return String(value >> 24) + "." + String((value >> 16) & 255) + "." +
           String((value >> 8) & 255) + "." + String(value & 255);
  }
};

constexpr int WL_CONNECTED = 1;
static struct Station {
  bool online = true;
  IPAddress address{192, 168, 0, 5};
  int status() const { return online ? WL_CONNECTED : 0; }
  IPAddress localIP() const { return address; }
} WiFi;

struct Multicast {
  struct Datagram {
    IPAddress ip;
    uint16_t port = 0;
    String body;
  };

  bool allowBind = false;
  bool allocated = false;
  bool allowSend = true;
  unsigned attempts = 0, stops = 0;
  std::vector<Datagram> sent;
  Datagram pending, receiving, sending;

  bool beginMulticast(IPAddress group, uint16_t port) {
    assert(group == IPAddress(239, 255, 255, 250) && port == 1900);
    ++attempts;
    allocated = true;  // The SDK can leave a transmit buffer after socket creation fails.
    return allowBind;
  }
  void stop() {
    ++stops;
    allocated = false;
    pending = receiving = sending = {};
  }
  int beginMulticastPacket() { return beginPacket(IPAddress(239, 255, 255, 250), 1900); }
  int beginPacket(IPAddress ip, uint16_t port) {
    assert(allocated && !sending.port);
    if (!allowSend) return 0;
    sending = {ip, port, {}};
    return 1;
  }
  size_t print(const String& body) {
    assert(sending.port);
    sending.body += body;
    return body.length();
  }
  int endPacket() {
    assert(sending.port);
    sent.push_back(std::move(sending));
    sending = {};
    return 1;
  }
  int parsePacket() {
    assert(allocated);
    if (!receiving.body.empty()) return 0;
    receiving = std::move(pending);
    pending = {};
    return static_cast<int>(receiving.body.size());
  }
  int read(char* out, size_t length) {
    const size_t count = std::min(length, receiving.body.size());
    std::memcpy(out, receiving.body.data(), count);
    receiving.body.erase(0, count);
    return static_cast<int>(count);
  }
  void flush() { receiving.body.clear(); }
  IPAddress remoteIP() const { return receiving.ip; }
  uint16_t remotePort() const { return receiving.port; }
};

enum Method { HTTP_SUBSCRIBE, HTTP_UNSUBSCRIBE };
struct WebServer {
  struct Client {
    IPAddress address;
    IPAddress remoteIP() const { return address; }
  };
  IPAddress remoteAddress;
  Method requestMethod = HTTP_SUBSCRIBE;
  String path = "/AVTransport/Event";
  std::map<std::string, String> incoming, outgoing;
  String requestBody, responseBody;
  int response = 0;
  std::function<void()> onSend;
  void handleClient() {}
  Client client() const { return {remoteAddress}; }
  Method method() const { return requestMethod; }
  String uri() const { return path; }
  String header(const char* key) const {
    const auto item = incoming.find(key);
    return item == incoming.end() ? String() : item->second;
  }
  String arg(const char* key) const { return std::strcmp(key, "plain") == 0 ? requestBody : String(); }
  void sendHeader(const char* key, const String& value) { outgoing[key] = value; }
  void send(int status, const char*, const String& body) {
    response = status;
    responseBody = body;
    if (onSend) onSend();
  }
};

static void esp_fill_random(void* output, size_t length) {
  static uint8_t serial = 0;
  std::memset(output, 0, length);
  static_cast<uint8_t*>(output)[0] = ++serial;
}

class Source {
public:
  enum class StreamKind { Unknown, Live, Finite };
  bool running = true;
  bool pending = false;
  bool suspended = false;
  bool failed = false;
  bool rejectPlay = false;
  bool ended = false;
  bool decoded = true;
  bool managedLive = false;
  bool openDeferred = false;
  bool lastPlayDeferred = false;
  StreamKind kind = StreamKind::Finite;
  uint32_t duration = 60;
  String stationName;
  uint32_t lastPcm = 100;
  uint32_t lastOutputPcm = 0;
  uint32_t position = 0;
  bool seekable = false;
  size_t backlog = 0;
  unsigned suspends = 0;
  unsigned resumes = 0;
  String resumedUri;
  std::vector<String> started;
  uint32_t playbackGeneration = 1;

  uint32_t generation() const { return playbackGeneration; }
  bool isRunning() const { return running || pending || backlog; }
  bool connectionPending() const { return pending; }
  bool connectionFailed() const { return failed; }
  bool completed() const { return ended; }
  bool hasDecodedAudio() const { return decoded; }
  uint32_t durationSec() const { return duration; }
  uint32_t positionSec() const { return position; }
  bool seek(uint32_t target) {
    if (!seekable) return false;
    ++playbackGeneration;
    position = target;
    lastPcm = lastOutputPcm = 0;
    pending = true;
    running = false;
    return true;
  }
  uint32_t lastDecodedPcmMs() const { return lastPcm; }
  uint32_t lastOutputPcmMs() const { return lastOutputPcm; }
  size_t outputBacklogBytes() const { return backlog; }
  StreamKind streamKind() const { return kind; }
  String streamStationName() const { return stationName; }
  bool manageCurrentLive(uint32_t current) {
    if (current != generation()) return false;
    managedLive = true;
    return true;
  }
  void setLiveRecoveryManaged(bool) {}
  void setOpenDeferred(bool defer) { openDeferred = defer; }
  bool canPlay(const char* uri) const { return uri && *uri && std::strlen(uri) < 1014; }
  bool play(const char* uri) {
    if (rejectPlay || !canPlay(uri)) return false;
    lastPlayDeferred = openDeferred;
    stop();
    started.emplace_back(uri);
    pending = true;
    return true;
  }
  void pause() { running = false; }
  void resume() { running = true; }
  void suspendNetwork() {
    ++suspends;
    suspended = true;
    running = pending = failed = false;
  }
  void stop() {
    ++playbackGeneration;
    running = pending = failed = ended = decoded = false;
    managedLive = false;
    lastPcm = lastOutputPcm = 0;
    position = 0;
    backlog = 0;
  }
  void clearNetworkSuspension() { suspended = false; }
  bool resumeNetwork(const char* uri, bool live) {
    assert(suspended && live == (kind == StreamKind::Live));
    ++playbackGeneration;
    ++resumes;
    resumedUri = uri;
    suspended = false;
    pending = true;
    lastPcm = lastOutputPcm = 0;
    backlog = 0;
    return true;
  }
  void receivePcm() {
    assert(pending);
    pending = false;
    running = decoded = true;
    lastPcm = lastOutputPcm = millis();
  }
};

struct RadioCatalog {
  static constexpr size_t MaxNameBytes = 64;
  enum class Result { Ok, Invalid, Duplicate, StorageError };
  struct Station {
    String id = "station";
    String name = "Test station";
    String url = "http://radio.test/live.mp3";
  };

  bool radioMode = false;
  bool rejectSave = false;
  bool otherAvailable = true;
  String selection = "station";
  Station other{"other", "Other station", "http://radio.test/other.mp3"};
  Station added;
  int count() const { return 1 + otherAvailable + (added.id == "added"); }
  String selectedId() const { return selection; }
  int indexOf(const String& id) const {
    if (id == "station") return 0;
    if (id == "other") return otherAvailable ? 1 : -1;
    return id == "added" && added.id == "added" ? 1 + otherAvailable : -1;
  }
  bool station(int index, Station& out) const {
    if (index < 0 || index >= count()) return false;
    if (index == 0) out = Station{};
    else if (index == 1 && otherAvailable) out = other;
    else out = added;
    return true;
  }
  static bool validUrl(const String& url) { return url.startsWith("http://") || url.startsWith("https://"); }
  bool containsUrl(const String& url) const {
    for (int index = 0; index < count(); ++index) {
      Station saved;
      if (station(index, saved) && saved.url == url) return true;
    }
    return false;
  }
  Result add(const Station* stations, size_t count) {
    if (!stations || count != 1 || stations[0].name.isEmpty() || !validUrl(stations[0].url)) return Result::Invalid;
    if (rejectSave) return Result::StorageError;
    if (containsUrl(stations[0].url)) return Result::Duplicate;
    added = Station{"added", stations[0].name, stations[0].url};
    return Result::Ok;
  }
  Result selectOrAdd(const Station& station) {
    if (rejectSave) return Result::StorageError;
    for (int index = 0; index < count(); ++index) {
      Station saved;
      if (this->station(index, saved) && saved.url == station.url) {
        setSelection(true, saved.id);
        return Result::Ok;
      }
    }
    const auto result = add(&station, 1);
    if (result != Result::Ok) return result;
    setSelection(true, added.id);
    return Result::Ok;
  }
  bool setSelection(bool radio, const String& id) {
    if (!id.isEmpty()) {
      if (indexOf(id) < 0) return false;
      selection = id;
    }
    radioMode = radio;
    return true;
  }
};

enum class DeviceRole { Single, Host, Slave };
struct Distributor {
  int slaveCount() const { return 0; }
  IPAddress slaveIP(int) const { return {}; }
  void sendCtrl(IPAddress, const char*) {}
};
struct Player {
  struct Stats {
    size_t ringBytes = 0, pendingBytes = 0;
    bool playing = false;
  } output;
  Stats stats() const { return output; }
  bool isPlaying() const { return output.playing; }
};

struct Settings {
  uint16_t castRadioDelay = 10;
  uint16_t castRadioDelaySeconds() const { return castRadioDelay; }
};

class ControlPanel {
public:
  enum class PlaybackAccess { Offline, Available, Maintenance };
  enum class PlaybackRecovery { None, Waiting, Reopening, Failed };
  enum class PlaybackOrigin { Local, Phone, Radio, Direct };
  enum class DirectStationSave { Pending, Saved, Failed };
  static constexpr int GenaServiceCount = 3;
  static constexpr int GenaSlotCount = 12;
  static constexpr uint8_t GenaPendingPerSlot = 2;
  struct SubState : Gena::Subscription {
    String callback;
    uint32_t expiresAt = 0, retryAt = 0;
    uint8_t queued = 0, failures = 0;
    bool active(uint32_t now) const { return ok() && static_cast<int32_t>(now - expiresAt) < 0; }
  };
  struct NotifyJob {
    String host, request;
    uint16_t port;
    int idx;
    uint32_t generation;
    bool initial;
  };
  struct NotifyResult { int idx; uint32_t generation; bool initial; bool sent; };

  Source source;
  Source* m_src = &source;
  Player* m_player = nullptr;
  struct { bool (*isPlaying)() = nullptr; } m_receiver;
  Distributor* m_dist = nullptr;
  RadioCatalog* m_radio = nullptr;
  Settings* m_set = nullptr;
  WebServer m_server;
  Multicast m_udpUpnp;
  IPAddress m_ssdpAddress, m_genaAddress;
  uint32_t m_lastSsdpBindAttempt = 0;
  uint32_t m_lastSsdpNotify = 0, m_ssdpBurstAt = 0;
  uint8_t m_ssdpBurstLeft = 0, m_ssdpFailedRounds = 0;
  bool m_ssdpRadioMode = false, m_radioSelected = false;
  SubState m_sub[GenaSlotCount];
  std::atomic<uint32_t> m_subGeneration[GenaSlotCount]{};
  std::vector<NotifyJob> jobs;
  std::vector<NotifyJob>* m_notifyQueue = &jobs;
  std::vector<NotifyResult> results;
  std::vector<NotifyResult>* m_notifyResults = &results;
  int failedNotifySlot = -1;
  DeviceRole m_role = DeviceRole::Single;
  PlaybackAccess m_playbackAccess = PlaybackAccess::Offline;
  PlaybackRecovery m_playbackRecovery = PlaybackRecovery::None;
  PlaybackOrigin m_origin = PlaybackOrigin::Phone;
  PlaybackOrigin m_previousOrigin = PlaybackOrigin::Local;
  struct RetiredCastPeer {
    IPAddress address;
    int64_t retiredAtUs;
  };
  static constexpr size_t RetiredCastPeerCount = 3;
  IPAddress m_castOwner;
  IPAddress m_previousCastOwner;
  IPAddress m_radioCastOwner;
  RetiredCastPeer m_retiredCastPeers[RetiredCastPeerCount]{};
  DirectStationSave m_directSave = DirectStationSave::Pending;
  String m_lastURI = "http://media.test/track.mp3";
  String m_phoneURI = m_lastURI;
  String m_nextURI, m_pendingNext, m_previousURI;
  MusicPlaylist::Tracks m_playlist;
  String m_playlistUri;
  size_t m_playlistIndex = 0;
  bool m_playlistAdvancePending = false;
  struct PlaylistFetch {
    String uri;
    uint32_t generation = 0;
    MusicPlaylist::Tracks tracks;
    MusicPlaylist::Result result = MusicPlaylist::Result::Unreachable;
    std::atomic<bool> cancelled{false};
    std::atomic<bool> done{false};
  };
  PlaylistFetch* m_playlistFetchJob = nullptr;
  PlaylistFetch* m_playlistFetchJobs[2]{};
  String m_playlistFetchUri, m_playlistFetchNextUri;
  IPAddress m_playlistFetchController;
  uint32_t m_playlistFetchGeneration = 0;
  bool m_playlistFetchPaused = false;
  String m_name = "LanDeck";
  String m_udn = "uuid:9d1a0365-738e-47ff-a418-0123456789ab";
  uint32_t m_configId = 7;
  int m_clrRetries = 0, m_volPct = 55;
  uint32_t m_clrLastMs = 0, m_clrSeq = 0, m_volSaveAt = 0, m_rcLastMs = 0;
  uint32_t m_falseSince = 0, m_runningChkMs = 0, m_seekSuppressUntil = 0, m_stopRetryUntil = 0, m_transitionUntil = 0;
  uint32_t m_radioPcmDeadline = 0, m_radioRetryAt = 0, m_radioStableSince = 0, m_radioRecoveryPcm = 0;
  uint32_t m_radioDrainSince = 0;
  uint32_t m_directSession = 0;
  uint32_t m_phoneEndedAt = 0;
  uint32_t m_liveCastCheckedGeneration = 0;
  String m_returnRadioId, m_returnRadioUrl;
  uint8_t m_radioRetryCount = 0;
  bool m_paused = false, m_userStopped = false, m_currentWasPlayed = true, m_lastRunning = true;
  bool m_pauseNotified = false, m_durationPending = false, m_stopSent = false, m_trackEndedOffline = false;
  bool m_radioOpening = false, m_radioStartPending = false, m_radioRetryPending = false, m_radioFailed = false;
  bool m_castRadioPending = false;
  bool m_volSavePending = false, m_rcDirty = false;
  bool m_muted = false;

  void queueSsdpBurst();
  void tickSsdpAnnouncements();
  void refreshDiscovery();
  bool sendNotify();
  void sendSearchResp(const IPAddress& ip, uint16_t port, const String& st, const String& usn);
  void handleSearch();
  void loop();
  void setPlaybackAccess(PlaybackAccess access);
  bool panelPlaybackRecovering() const;
  bool panelPlaybackRecoveryFailed() const;
  void failPlaybackRecovery();
  void pollPlaybackRecovery();
  void pollTransportState();
  void onTrackEnded();
  void setNextTrackUri(const String& url);
  bool canQueueNextTrack() const;
  bool queueNextTrack(bool manual = false);
  bool startQueuedNextTrack();
  bool canPlayPreviousTrack() const;
  bool playPreviousTrack();
  static constexpr size_t NoPlaylistTrack = static_cast<size_t>(-1);
  bool startTrack(const String& url, PlaybackOrigin origin, bool rememberPrevious = true,
                  size_t playlistIndex = NoPlaylistTrack);
  bool playPlaylist(MusicPlaylist::Tracks tracks, PlaybackOrigin origin = PlaybackOrigin::Local,
                    String playlistUri = String());
  void clearPlaylist();
  bool canStepPlaylist(int direction) const;
  bool stepPlaylist(int direction);
  bool replayCurrentTrack();
  bool playlistFetchPending() const { return !m_playlistFetchUri.isEmpty(); }
  bool beginPlaylistFetch(const String& uri, const IPAddress& controller);
  bool launchPlaylistFetch();
  bool schedulePlaylistFetch();
  static void playlistFetchTask(void* arg);
  void pollPlaylistFetch();
  void cancelPlaylistFetch();
  void resumePlayback();
  void pausePlayback();
  void stopPlayback();
  void clearRadioReturn();
  void handleDesc();
  void handleSCPD();
  void handleEvent();
  void handleAVTransport();
  void clearCastHandover();
  void recordCastController(const IPAddress& address);
  bool isRetiredCastController(const IPAddress& address) const;
  void handleCM();
  void handleRC();
  void sendPendingInitialEvents();
  void sendRcLastChange();
  void clearGenaSlot(int idx);
  void expireGenaSubscriptions(uint32_t now);
  bool hasGenaSubscriber(int service) const;
  void collectNotifyResults();
  String rcLastChangeBody();
  String avtLastChangeBody(const char* state);
  bool sendEventService(int service, const String& body);
  bool sendEventSub(int idx, const String& body);
  bool sendEventLastChange(const char* state);
  const String& avtCurrentUri() const;
  const String& avtMediaUri() const;
  const String& avtNextUri() const;
  size_t avtTrackCount() const;
  size_t avtTrackNumber() const;
  bool sourceOutputActive() const;
  const char* panelStateLabel() const;
  const char* avtActions() const;
  const char* avtState() const;
  const char* avtTransportStatus() const;
  bool panelRadioAvailable() const;
  bool panelRadioHasStations() const;
  bool panelRadioMode() const { return m_radioSelected; }
  String panelRadioStationName() const;
  bool panelSetRadioMode(bool radio);
  bool panelSelectRadio(const String& id);
  bool stepRadioStation(int direction);
  bool panelNext();
  bool panelPrevious();
  void tickRadio();
  void tickLiveRadioCast();
  RadioCatalog::Result storePlayingStation(bool select);
  void resetRadioRecovery();
  void requestRadioPlayback();
  bool startSomaFmCast(const String& url, const IPAddress& controller);
  bool hasRadioCast() const { return m_radioSelected && m_radioCastOwner != IPAddress(); }
  void retryRadio(uint32_t now, const char* reason);
  bool radioOutputDraining(uint32_t now, bool terminal);
  void failRadio(uint32_t now, const char* reason);

  bool playbackBlocked() const { return m_playbackAccess != PlaybackAccess::Available; }
  bool canPauseWhileOffline() const {
    return m_playbackAccess == PlaybackAccess::Offline && m_playbackRecovery == PlaybackRecovery::Waiting;
  }
  bool muted() const { return m_muted; }
  void setMuteState(bool on) { m_muted = on; }
  void setVolumePct(int volume, bool) { m_volPct = volume; }
  int panelVolumePct() const { return m_volPct; }
  void expireTuningPreview() {}
  void tickDirectStation() {}
  void flushVolumeSave() {}
  void sendAllSlaves(const char*) {}
  void sendClrAll() {}

  static constexpr int pdTRUE = 1;
  int xQueueSend(std::vector<NotifyJob>* queue, NotifyJob** job, int) {
    queue->push_back(**job);
    results.push_back({(*job)->idx, (*job)->generation, (*job)->initial, (*job)->idx != failedNotifySlot});
    delete *job;
    return pdTRUE;
  }
  int xQueueReceive(std::vector<NotifyResult>* queue, NotifyResult* result, int) {
    if (queue->empty()) return 0;
    *result = queue->front();
    queue->erase(queue->begin());
    return pdTRUE;
  }

  void tick() { clockMs += 100; loop(); }
  int request(Method method, const String& sid, const String& callback = {}) {
    m_server.requestMethod = method;
    m_server.incoming = {{"SID", sid}, {"CALLBACK", callback}};
    m_server.outgoing.clear();
    handleEvent();
    return m_server.response;
  }
  String subscribe(const char* callback) {
    assert(request(HTTP_SUBSCRIBE, {}, callback) == 200);
    return m_server.outgoing.at("SID");
  }
  int soapEnvelope(const String& envelope, const String& header = {},
                   void (ControlPanel::*handle)() = &ControlPanel::handleAVTransport) {
    m_server.incoming = {{"SOAPACTION", header}};
    m_server.requestBody = envelope;
    (this->*handle)();
    return m_server.response;
  }
  int soap(const String& action, const String& arguments = {}) {
    return soapEnvelope("<s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\">"
                        "<s:Body><u:" + action + " xmlns:u=\"urn:schemas-upnp-org:service:AVTransport:1\">" +
                        arguments + "</u:" + action + "></s:Body></s:Envelope>",
                        "\"urn:schemas-upnp-org:service:AVTransport:1#" + action + "\"");
  }
};

#include "soap_request.h"

static String upnpTime(uint32_t sec);
static String xmlEscape(const String& s);
#include "dlna_methods.inc"

static void expectEvent(const ControlPanel::NotifyJob& event, const String& sid,
                        unsigned seq, const char* host, const char* state) {
  assert(event.host == host);
  assert(event.initial == (seq == 0));
  assert(event.request.find("SID: " + sid + "\r\nSEQ: " + std::to_string(seq) + "\r\n") != String::npos);
  if (event.request.find(std::string("TransportState val=&quot;") + state + "&quot;") == String::npos) {
    std::fprintf(stderr, "Expected %s in GENA event %u:\n%s\n", state, seq, event.request.c_str());
    assert(false);
  }
}

static void testPlaybackFeedback() {
  clockMs = 1500;
  ControlPanel panel;
  Player player;
  panel.m_player = &player;
  panel.m_lastRunning = false;
  panel.setPlaybackAccess(ControlPanel::PlaybackAccess::Available);
  panel.loop();
  const String sid = panel.subscribe("<http://phone.test:1400/event>");
  panel.tick();
  assert(std::strcmp(panel.panelStateLabel(), "BUFFERING") == 0);
  assert(panel.jobs.size() == 1);
  expectEvent(panel.jobs.back(), sid, 0, "phone.test", "TRANSITIONING");
  assert(panel.soap("GetMediaInfo") == 200);
  assert(panel.m_server.responseBody.find("<PlayMedium>NETWORK</PlayMedium>") != String::npos);
  assert(panel.m_server.responseBody.find("<CurrentURIMetaData></CurrentURIMetaData>") != String::npos);
  assert(panel.m_server.responseBody.find("<NextURIMetaData></NextURIMetaData>") != String::npos);

  panel.source.seekable = true;
  assert(panel.soap("Seek", "<x:Unit xmlns:x=\"urn:test\"> REL_TIME </x:Unit>"
                            "<Target> 0:00:16 </Target>") == 200);
  assert(panel.soap("GetPositionInfo") == 200);
  assert(panel.m_server.responseBody.find("<RelTime>0:00:16</RelTime>") != String::npos);
  panel.source.receivePcm();
  player.output.playing = true;
  assert(std::strcmp(panel.panelStateLabel(), "PLAYING") == 0);  // Both see output before the timer ends.
  assert(std::strcmp(panel.avtState(), "PLAYING") == 0);
  panel.tick();
  expectEvent(panel.jobs.back(), sid, 1, "phone.test", "PLAYING");
  assert(panel.jobs.back().request.find("CurrentMediaDuration val=&quot;0:01:00&quot;") != String::npos);

  // An empty output buffer during refilling must not send a false track end.
  player.output.playing = false;
  panel.tick();
  expectEvent(panel.jobs.back(), sid, 2, "phone.test", "TRANSITIONING");
  assert(std::strcmp(panel.avtState(), "TRANSITIONING") == 0);
  clockMs += 500;
  panel.loop();
  assert(panel.jobs.size() == 3);
  const String freshSid = panel.subscribe("<http://other-phone.test:1400/event>");
  panel.tick();
  expectEvent(panel.jobs.back(), freshSid, 0, "other-phone.test", "TRANSITIONING");
  assert(panel.request(HTTP_UNSUBSCRIBE, freshSid) == 200);
  assert(panel.soap("Pause") == 200);
  panel.tick();
  expectEvent(panel.jobs.back(), sid, 3, "phone.test", "PAUSED_PLAYBACK");
  assert(panel.soap("Stop") == 200);
  clockMs += 300;
  panel.loop();
  expectEvent(panel.jobs.back(), sid, 4, "phone.test", "STOPPED");
}

static constexpr size_t SsdpPacketsPerRound = 6;

static void expectDiscoveryPacket(const Multicast::Datagram& packet, const ControlPanel& panel,
                                  const String& target, IPAddress destination, uint16_t port,
                                  bool announce) {
  assert(packet.ip == destination && packet.port == port);
  assert(packet.body.startsWith(announce ? "NOTIFY * HTTP/1.1\r\n" : "HTTP/1.1 200 OK\r\n"));
  if (announce) assert(packet.body.find("\r\nNTS: ssdp:alive\r\n") != String::npos);
  const String usn = target == panel.m_udn ? panel.m_udn : String(panel.m_udn + "::" + target);
  assert(packet.body.find("\r\nUSN: " + usn + "\r\n") != String::npos);
  assert(packet.body.find("\r\nLOCATION: http://" + WiFi.localIP().toString() + "/desc.xml\r\n") != String::npos);
  assert(packet.body.size() <= 512 && packet.body.substr(packet.body.size() - 4) == "\r\n\r\n");
}

static void expectDiscoveryRound(const ControlPanel& panel, IPAddress destination, uint16_t port, bool announce) {
  const auto& packets = panel.m_udpUpnp.sent;
  assert(packets.size() == SsdpPacketsPerRound);
  const String targets[] = {"upnp:rootdevice", panel.m_udn, "urn:schemas-upnp-org:device:MediaRenderer:1",
                            "urn:schemas-upnp-org:service:AVTransport:1",
                            "urn:schemas-upnp-org:service:RenderingControl:1",
                            "urn:schemas-upnp-org:service:ConnectionManager:1"};
  for (const auto& target : targets) {
    const String header = (announce ? "\r\nNT: " : "\r\nST: ") + target + "\r\n";
    auto matches = [&](const Multicast::Datagram& packet) { return packet.body.find(header) != String::npos; };
    assert(std::count_if(packets.begin(), packets.end(), matches) == 1);
    expectDiscoveryPacket(*std::find_if(packets.begin(), packets.end(), matches), panel,
                          target, destination, port, announce);
  }
}

static void testSsdpCadence() {
  clockMs = UINT32_MAX - 50;
  randomValue = 99;
  ControlPanel panel;
  panel.m_udpUpnp.allowBind = true;
  panel.m_radioSelected = true;
  panel.setPlaybackAccess(ControlPanel::PlaybackAccess::Available);

  auto poll = [&](uint32_t elapsed, unsigned rounds) {
    clockMs += elapsed;
    panel.loop();
    assert(panel.m_udpUpnp.sent.size() == rounds * SsdpPacketsPerRound);
  };
  poll(0, 0);
  poll(98, 0);
  poll(1, 1);  // The randomized initial burst crosses clock wrap.
  expectDiscoveryRound(panel, IPAddress(239, 255, 255, 250), 1900, true);
  poll(499, 1);
  poll(1, 2);
  poll(499, 2);
  poll(1, 3);
  poll(4999, 3);
  poll(1, 4);

  panel.m_radioSelected = false;
  poll(0, 4);
  poll(98, 4);
  poll(1, 5);
  poll(499, 5);
  poll(1, 6);
  poll(1600, 7);  // A delayed loop sends only one round.
  poll(0, 7);
  panel.m_paused = true;
  poll(2499, 7);
  poll(1, 8);  // Playback pause still leaves phone discovery available.
  randomValue = 0;
}

static void testSsdpRestartsAfterSameIpDisconnect() {
  clockMs = 100;
  ControlPanel panel;
  panel.m_src = nullptr;
  panel.m_udpUpnp.allowBind = true;
  using Access = ControlPanel::PlaybackAccess;
  panel.setPlaybackAccess(Access::Available);
  panel.loop();
  assert(panel.m_udpUpnp.sent.size() == SsdpPacketsPerRound);
  panel.setPlaybackAccess(Access::Offline);
  clockMs += 800;
  panel.loop();
  assert(panel.m_udpUpnp.sent.size() == SsdpPacketsPerRound);

  panel.setPlaybackAccess(Access::Available);
  panel.loop();
  assert(panel.m_udpUpnp.attempts == 2 && panel.m_udpUpnp.sent.size() == 2 * SsdpPacketsPerRound);
  clockMs += 500;
  panel.loop();
  clockMs += 500;
  panel.loop();
  assert(panel.m_udpUpnp.sent.size() == 4 * SsdpPacketsPerRound);

  panel.setPlaybackAccess(Access::Maintenance);
  clockMs += 5000;
  panel.loop();
  assert(panel.m_udpUpnp.sent.size() == 4 * SsdpPacketsPerRound);
  ControlPanel slave;
  slave.m_role = DeviceRole::Slave;
  slave.setPlaybackAccess(Access::Available);
  slave.loop();
  assert(slave.m_udpUpnp.attempts == 0 && slave.m_udpUpnp.sent.empty());
}

static void testSsdpSearch() {
  clockMs = 100;
  ControlPanel panel;
  panel.m_radioSelected = true;  // A phone may discover and take over from radio.
  panel.m_udpUpnp.allowBind = true;
  panel.m_udpUpnp.allowSend = false;
  panel.setPlaybackAccess(ControlPanel::PlaybackAccess::Available);
  panel.loop();  // Failed send initialization must never write a packet.
  assert(panel.m_udpUpnp.allocated && panel.m_udpUpnp.sent.empty());
  panel.m_udpUpnp.allowSend = true;

  const IPAddress phone(192, 168, 0, 42);
  constexpr uint16_t PhonePort = 39001;
  auto search = [&](const String& target) {
    panel.m_udpUpnp.pending = {phone, PhonePort,
                               "M-SEARCH * HTTP/1.1\r\nHOST: 239.255.255.250:1900\r\n"
                               "MAN: \"ssdp:discover\"\r\nMX: 2\r\nsT: " + target + "\r\n\r\n"};
    panel.loop();
  };
  panel.m_udpUpnp.pending = {phone, PhonePort, "NOTIFY * HTTP/1.1\r\nX-Filler: " + String(700, 'x') + "\r\n\r\n"};
  panel.loop();
  assert(panel.m_udpUpnp.sent.empty());
  search("ssdp:all");  // The preceding oversized datagram must not block a later request.
  expectDiscoveryRound(panel, phone, PhonePort, false);
  panel.m_udpUpnp.sent.clear();

  const String transport = "urn:schemas-upnp-org:service:AVTransport:1";
  search(transport);
  assert(panel.m_udpUpnp.sent.size() == 1);
  const auto& response = panel.m_udpUpnp.sent.front();
  assert(response.body.find("\r\nST: " + transport + "\r\n") != String::npos);
  expectDiscoveryPacket(response, panel, transport, phone, PhonePort, false);
  search("urn:schemas-upnp-org:service:Unsupported:1");
  assert(panel.m_udpUpnp.sent.size() == 1);
}

static void testSsdpSendFailuresRebindOnlyDiscovery() {
  clockMs = 100;
  ControlPanel panel;
  panel.m_udpUpnp.allowBind = true;
  panel.m_udpUpnp.allowSend = false;
  panel.setPlaybackAccess(ControlPanel::PlaybackAccess::Available);
  panel.loop();
  const String sid = panel.subscribe("<http://phone.test:1400/event>");
  const auto generation = panel.m_subGeneration[0].load();
  clockMs += 500;
  panel.loop();
  assert(panel.m_udpUpnp.allocated && panel.m_udpUpnp.attempts == 1);
  clockMs += 500;
  panel.loop();
  assert(!panel.m_udpUpnp.allocated && panel.m_ssdpAddress == IPAddress());
  assert(panel.m_genaAddress == WiFi.localIP() && panel.m_subGeneration[0] == generation);
  assert(panel.request(HTTP_SUBSCRIBE, sid) == 200);

  panel.m_udpUpnp.allowSend = true;
  clockMs += 999;
  panel.loop();
  assert(panel.m_udpUpnp.attempts == 1 && panel.m_udpUpnp.sent.empty());
  ++clockMs;
  panel.loop();
  assert(panel.m_udpUpnp.attempts == 2 && panel.m_ssdpAddress == WiFi.localIP());
  expectDiscoveryRound(panel, IPAddress(239, 255, 255, 250), 1900, true);
  assert(panel.m_subGeneration[0] == generation && panel.request(HTTP_SUBSCRIBE, sid) == 200);
}

static void testSoapTransportUris() {
  ControlPanel panel;
  panel.m_playbackAccess = ControlPanel::PlaybackAccess::Available;
  const String envelope =
      "<?xml version=\"1.0\"?><s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\">"
      "<s:Header><!-- <u:Stop/> --><x:ActualHeader xmlns:x=\"urn:test\">"
      "<x:Body><x:Stop/></x:Body></x:ActualHeader></s:Header><s:Body>"
      "<av:SetAVTransportURI\n xmlns:av=\"urn:schemas-upnp-org:service:AVTransport:1\">"
      "<av:CurrentURIMetaData><CurrentURI>http://radio.test/wrong.mp3</CurrentURI></av:CurrentURIMetaData>"
      "<av:CurrentURI xmlns:z=\"urn:test\" > HTTPS://media.test/song.mp3?id=1&amp;name=&#x96EA;"
      "<!-- comment --><![CDATA[&token=abc]]>&#38;q=&apos; </av:CurrentURI>"
      "</av:SetAVTransportURI></s:Body></s:Envelope>";
  assert(panel.soapEnvelope(envelope, "\"urn:schemas-upnp-org:service:AVTransport:1#Stop\"") == 500);
  assert(panel.m_server.responseBody.find("<errorCode>401</errorCode>") != String::npos);
  assert(panel.source.started.empty());
  assert(panel.soapEnvelope(envelope) == 200);  // Accept the real Body action with no SOAPACTION header.
  assert(panel.source.started == std::vector<String>{"https://media.test/song.mp3?id=1&name=雪&token=abc&q='"});
  panel.source.receivePcm();
  panel.tick();
  const String nextArgs =
      "<n:NextURI xmlns:n=\"urn:test\">https://media.test/next.mp3?x=&amp;amp;</n:NextURI>";
  assert(panel.soap("SetNextAVTransportURI", nextArgs) == 200);
  assert(panel.m_nextURI == "https://media.test/next.mp3?x=&amp;");

  for (const String& args : std::vector<String>{
           "<CurrentURIMetaData><CurrentURI>https://media.test/fake</CurrentURI></CurrentURIMetaData>",
           "<CurrentURI>ftp://media.test/invalid.mp3</CurrentURI>",
           "<CurrentURI>https:///invalid.mp3</CurrentURI>",
           "<CurrentURI>https://media.test/f?x=&unknown;</CurrentURI>",
           "<CurrentURI>https://media.test/f?x=&#0;</CurrentURI>",
           "<CurrentURI>https://media.test/f?x=&#x110000;</CurrentURI>",
           "<CurrentURI>https://media.test/f<Other/></CurrentURI>",
           "<CurrentURI>https://media.test/" + String(1014, 'a') + "</CurrentURI>"}) {
    assert(panel.soap("SetAVTransportURI", args) == 500);
    assert(panel.m_server.responseBody.find("<errorCode>402</errorCode>") != String::npos);
  }
  assert(panel.soap("SetNextAVTransportURI",
                    "<NextURI>https://media.test/" + String(1014, 'a') + "</NextURI>") == 500);
  assert(panel.m_nextURI == "https://media.test/next.mp3?x=&amp;");
  panel.source.rejectPlay = true;
  assert(panel.soap("SetAVTransportURI", "<CurrentURI>https://media.test/unqueueable</CurrentURI>") == 500);
  assert(panel.m_server.responseBody.find("<errorCode>501</errorCode>") != String::npos);
  assert(panel.source.started.size() == 1 && panel.source.running);
  assert(panel.m_nextURI == "https://media.test/next.mp3?x=&amp;");
  panel.source.rejectPlay = false;

  assert(panel.panelNext() && !panel.m_pendingNext.isEmpty());
  assert(panel.soap("SetNextAVTransportURI", "<NextURI />") == 200);
  assert(panel.m_nextURI.isEmpty() && panel.m_pendingNext.isEmpty());
  assert(panel.soap("SetNextAVTransportURI", nextArgs) == 200);
  assert(panel.panelNext() && !panel.m_pendingNext.isEmpty());
  assert(panel.soap("SetAVTransportURI", "<CurrentURI />") == 200);
  assert(panel.m_pendingNext.isEmpty() && panel.m_nextURI.isEmpty() && !panel.source.running);
  assert(std::strcmp(panel.avtState(), "NO_MEDIA_PRESENT") == 0);
  assert(panel.soap("GetMediaInfo") == 200);
  assert(panel.m_server.responseBody.find("<NrTracks>0</NrTracks>") != String::npos);
  assert(panel.soap("Play") == 200);
  panel.onTrackEnded();
  panel.tick();
  assert(panel.source.started.size() == 1 && !panel.m_castRadioPending);

  panel.m_radioSelected = true;
  panel.m_origin = ControlPanel::PlaybackOrigin::Radio;
  panel.m_radioRetryPending = true;
  panel.source.running = true;
  assert(panel.soap("SetAVTransportURI", "<CurrentURI></CurrentURI>") == 200);
  assert(panel.m_radioSelected && panel.m_radioRetryPending && panel.source.running);
}

static void testSomaFmRadioCast() {
  clockMs = 500;
  ControlPanel panel;
  RadioCatalog radio;
  panel.m_radio = &radio;
  panel.m_playbackAccess = ControlPanel::PlaybackAccess::Available;
  const IPAddress phone(192, 168, 0, 21), other(192, 168, 0, 22);
  const String station = "https://ice5.somafm.com/groovesalad-128-mp3";
  const auto soap = [&](const IPAddress& peer, const char* action, const String& args = {}) {
    panel.m_server.remoteAddress = peer;
    return panel.soap(action, args);
  };
  const auto cast = [&](const String& uri) {
    assert(soap(phone, "SetAVTransportURI", "<CurrentURI>" + uri + "</CurrentURI>") == 200);
  };
  for (const char* uri : {"https://ice.somafm.com/groovesalad", "https://somafm.com/groovesalad.pls",
                          "https://somafm.com/m3u/groovesalad130.m3u"}) {
    cast(uri);
    assert(panel.hasRadioCast() && !panel.playlistFetchPending() && radio.added.url == uri);
  }
  for (const char* uri : {"https://ice.somafm.com.example.test/groovesalad",
                          "https://ice.somafm.com@elsewhere.test/groovesalad",
                          "https://somafm.com/download/groovesalad.mp3",
                          "https://ice.somafm.com/groovesalad?redirect=where"}) {
    cast(uri);
    assert(!panel.hasRadioCast() && panel.m_origin == ControlPanel::PlaybackOrigin::Phone);
  }
  panel.source.started.clear();
  cast(station);
  assert(radio.count() == 3 && radio.radioMode && radio.selection == "added");
  assert(panel.hasRadioCast() && panel.m_radioStartPending);
  assert(panel.avtCurrentUri() == station && std::strcmp(panel.avtState(), "TRANSITIONING") == 0);
  assert(soap(phone, "Play") == 200);
  panel.tickRadio();
  assert(panel.m_origin == ControlPanel::PlaybackOrigin::Radio && panel.source.started.size() == 1);
  panel.source.kind = Source::StreamKind::Live;
  panel.source.receivePcm();
  panel.tickRadio();
  assert(std::strcmp(panel.avtState(), "PLAYING") == 0);
  cast(station);
  panel.tickRadio();
  assert(radio.count() == 3 && panel.source.started.size() == 1);
  assert(soap(other, "Stop") == 200 && panel.source.running);
  assert(soap(phone, "Stop") == 200 && !panel.source.isRunning());
  assert(std::strcmp(panel.avtState(), "STOPPED") == 0);
  assert(soap(phone, "Play") == 200 && panel.m_radioStartPending);
  assert(soap(phone, "Stop") == 200 && !panel.m_radioStartPending);
  panel.tickRadio();
  assert(panel.source.started.size() == 1);
  assert(soap(phone, "Play") == 200);
  panel.tickRadio();
  assert(panel.source.started.size() == 2);
  cast("https://media.test/normal.mp3");
  assert(!panel.hasRadioCast() && !radio.radioMode &&
         panel.m_origin == ControlPanel::PlaybackOrigin::Phone && panel.source.started.size() == 3);
  radio.rejectSave = true;
  cast(station);
  assert(!panel.hasRadioCast() && !radio.radioMode &&
         panel.m_origin == ControlPanel::PlaybackOrigin::Phone && panel.source.started.size() == 4);
}

static void testCastHandover() {
  clockMs = UINT32_MAX - 50;
  ControlPanel panel;
  panel.m_playbackAccess = ControlPanel::PlaybackAccess::Available;
  const IPAddress phone(192, 168, 0, 21), tablet(192, 168, 0, 22), other(192, 168, 0, 23);
  const IPAddress fourth(192, 168, 0, 24), fifth(192, 168, 0, 25);
  const String first = "https://media.test/first.mp3", second = "https://media.test/second.mp3";
  const String queued = "https://media.test/next.mp3", nextArgs = "<NextURI>" + queued + "</NextURI>";
  const auto soap = [&](const IPAddress& peer, const char* action, const String& args = {}) {
    panel.m_server.remoteAddress = peer;
    return panel.soap(action, args);
  };
  const auto cast = [&](const IPAddress& peer, const String& uri) {
    return soap(peer, "SetAVTransportURI", "<CurrentURI>" + uri + "</CurrentURI>");
  };
  const auto expectRetired = [&](const IPAddress& peer, const char* action, const String& args = {}) {
    assert(soap(peer, action, args) == 500);
    assert(panel.m_server.responseBody.find("<errorCode>701</errorCode>") != String::npos);
  };

  assert(cast(phone, first) == 200);
  assert(soap(phone, "SetNextAVTransportURI", nextArgs) == 200);
  assert(cast(tablet, second) == 200 && panel.m_nextURI.isEmpty());
  panel.source.receivePcm();
  panel.source.seekable = true;
  assert(soap(tablet, "SetNextAVTransportURI", nextArgs) == 200);
  for (const char* action : {"Stop", "Pause", "Play", "Next", "Previous"}) expectRetired(phone, action);
  expectRetired(phone, "Seek", "<Unit>ABS_TIME</Unit><Target>0:00:12</Target>");
  expectRetired(phone, "SetNextAVTransportURI", "<NextURI />");
  expectRetired(phone, "SetNextAVTransportURI", "<NextURI>https://media.test/stale.mp3</NextURI>");
  expectRetired(phone, "SetAVTransportURI", "<CurrentURI />");
  assert(panel.source.running && panel.source.positionSec() == 0 && !panel.m_paused);
  assert(panel.m_nextURI == queued && panel.m_pendingNext.isEmpty());
  assert(soap(phone, "GetMediaInfo") == 200);
  assert(panel.m_server.responseBody.find("<CurrentURI>" + second + "</CurrentURI>") != String::npos);
  assert(panel.soapEnvelope("<s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\"><s:Body>"
                            "<SetVolume><DesiredVolume>37</DesiredVolume></SetVolume>"
                            "</s:Body></s:Envelope>", {}, &ControlPanel::handleRC) == 200);
  assert(panel.m_volPct == 37);

  assert(cast(phone, "ftp://media.test/invalid.mp3") == 500);
  assert(panel.m_server.responseBody.find("<errorCode>402</errorCode>") != String::npos);
  panel.source.rejectPlay = true;
  assert(cast(phone, first) == 500);
  assert(panel.m_server.responseBody.find("<errorCode>501</errorCode>") != String::npos);
  panel.source.rejectPlay = false;
  assert(panel.m_nextURI == queued);
  assert(soap(other, "Pause") == 200 && panel.m_paused);
  expectRetired(phone, "Play");
  assert(panel.m_paused && soap(tablet, "Play") == 200 && !panel.m_paused);

  assert(cast(phone, first) == 200);
  expectRetired(tablet, "Stop");
  assert(cast(other, second) == 200);
  assert(cast(fourth, first) == 200);
  assert(cast(fifth, second) == 200);
  for (const auto& peer : {phone, other, fourth}) expectRetired(peer, "Play");
  assert(soap(tablet, "Play") == 200);  // The oldest of four displaced peers has shared control again.
  clockMs += 3999;
  expectRetired(fourth, "Stop");
  ++clockMs;
  assert(soap(fourth, "Stop") == 200 && panel.m_userStopped);

  assert(cast(phone, first) == 200 && cast(tablet, second) == 200);
  assert(cast(IPAddress(), first) == 200);
  assert(cast(other, second) == 200 && soap(phone, "Pause") == 200);
  assert(cast(phone, first) == 200 && cast(tablet, second) == 200);
  assert(panel.startTrack("https://media.test/local.mp3", ControlPanel::PlaybackOrigin::Local));
  assert(cast(other, second) == 200 && soap(phone, "Pause") == 200);
}

static void testPhoneTrackNavigation() {
  clockMs = 100;
  ControlPanel panel;
  panel.m_playbackAccess = ControlPanel::PlaybackAccess::Available;
  panel.m_server.remoteAddress = IPAddress(192, 168, 0, 21);
  panel.m_lastURI = panel.m_phoneURI = "";
  panel.m_currentWasPlayed = false;
  panel.source.stop();
  panel.loop();
  const String sid = panel.subscribe("<http://phone.test:1400/event>");
  panel.tick();
  expectEvent(panel.jobs.back(), sid, 0, "phone.test", "NO_MEDIA_PRESENT");

  const String first = "https://media.test/first.mp3", second = "https://media.test/second.mp3";
  const String third = "https://media.test/third.mp3", fourth = "https://media.test/fourth.mp3";
  const String fifth = "https://media.test/fifth.mp3";
  const auto setCurrent = [&](const String& track) {
    assert(panel.soap("SetAVTransportURI", "<CurrentURI>" + track + "</CurrentURI>") == 200);
  };
  const auto preload = [&](const String& track) {
    assert(panel.soap("SetNextAVTransportURI", "<NextURI>" + track + "</NextURI>") == 200);
  };
  unsigned sequence = 0;
  const auto expectTrackEvent = [&](const char* event, const String& track) {
    assert(panel.jobs.size() == ++sequence + 1);
    expectEvent(panel.jobs.back(), sid, sequence, "phone.test", event);
    assert(panel.jobs.back().request.find("CurrentTrackURI val=&quot;" + track + "&quot;") != String::npos);
  };
  const auto receiveTrack = [&](const String& track) {
    panel.source.receivePcm();
    panel.tick();
    expectTrackEvent("PLAYING", track);
  };

  setCurrent(first);
  expectTrackEvent("TRANSITIONING", first);
  receiveTrack(first);
  assert(panel.soap("Pause") == 200);
  panel.tick();
  expectTrackEvent("PAUSED_PLAYBACK", first);
  preload(second);
  panel.tick();
  assert(panel.source.started == std::vector<String>{first} && panel.m_paused);

  assert(panel.soap("Next") == 200);
  panel.tick();
  assert((panel.source.started == std::vector<String>{first, second}));
  assert(!panel.m_paused && panel.m_pendingNext.isEmpty() && panel.m_nextURI.isEmpty());
  expectTrackEvent("TRANSITIONING", second);
  receiveTrack(second);

  assert(panel.soap("Previous") == 200);
  expectTrackEvent("TRANSITIONING", first);
  receiveTrack(first);
  assert(panel.soap("Pause") == 200);
  panel.tick();
  expectTrackEvent("PAUSED_PLAYBACK", first);
  setCurrent(third);
  assert(!panel.m_paused && panel.source.started.back() == third);
  expectTrackEvent("TRANSITIONING", third);
  receiveTrack(third);

  preload(fourth);
  panel.source.running = false;
  panel.source.ended = true;
  panel.onTrackEnded();
  assert(panel.m_pendingNext == fourth);
  preload(fifth);
  assert(panel.soap("Play") == 200);  // Acknowledging Play must preserve the already queued fourth track.
  assert(panel.soap("Next") == 200);
  panel.tick();
  assert((panel.source.started == std::vector<String>{first, second, first, third, fourth}));
  assert(panel.m_nextURI == fifth);
  expectTrackEvent("TRANSITIONING", fourth);
  receiveTrack(fourth);
  assert(panel.soap("SetNextAVTransportURI", "<NextURI />") == 200);
  assert(panel.soap("Next") == 200);  // No URI supplied, so the app can still choose the next track.
  panel.tick();
  assert(panel.source.started.size() == 5 && panel.source.running);
  panel.source.running = false;
  panel.source.ended = true;
  panel.onTrackEnded();
  expectTrackEvent("STOPPED", fourth);

  panel.m_server.remoteAddress = IPAddress(192, 168, 0, 22);
  setCurrent(first);
  assert(panel.soap("Previous") == 200);
  assert(panel.source.started.size() == 6 && panel.source.started.back() == first);
}

static void testSoapRendererCapabilities() {
  ControlPanel panel;
  const auto request = [&](void (ControlPanel::*handle)(), const String& action) {
    return panel.soapEnvelope("<s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\">"
                              "<s:Body>" + action + "</s:Body></s:Envelope>", {}, handle);
  };
  assert(request(&ControlPanel::handleCM, "<GetCurrentConnectionInfo/>") == 200);
  assert(panel.m_server.responseBody.find("<Direction>Input</Direction>") != String::npos);
  assert(request(&ControlPanel::handleCM, "<GetProtocolInfo/>") == 200);
  assert(panel.m_server.responseBody.find("http-get:*:audio/x-m4a:*") != String::npos);
  assert(panel.soap("GetTransportSettings", "<InstanceID>0</InstanceID>") == 200);
  assert(panel.m_server.responseBody.find("<PlayMode>NORMAL</PlayMode>") != String::npos);
  assert(panel.m_server.responseBody.find("<RecQualityMode>NOT_IMPLEMENTED</RecQualityMode>") != String::npos);
  assert(request(&ControlPanel::handleRC,
    "<SetVolume xmlns:p=\"urn:schemas-upnp-org:service:RenderingControl:1\">"
    "<p:DesiredVolume> 32 </p:DesiredVolume></SetVolume>") == 200);
  assert(panel.panelVolumePct() == 32);
  assert(request(&ControlPanel::handleRC, "<SetVolume><DesiredVolume>abc</DesiredVolume></SetVolume>") == 500);
  assert(panel.panelVolumePct() == 32);
  assert(request(&ControlPanel::handleRC, "<SetMute><DesiredMute>true</DesiredMute></SetMute>") == 200);
  assert(panel.muted());
  assert(request(&ControlPanel::handleRC, "<SetMute/>") == 500);
  assert(panel.muted());
}

static void testPhoneTrackEnd(bool preloaded) {
  clockMs = 100;
  Settings settings;
  RadioCatalog radio;
  ControlPanel panel;
  panel.m_radio = &radio;
  panel.m_set = &settings;
  panel.setPlaybackAccess(ControlPanel::PlaybackAccess::Available);
  panel.loop();
  const String sid = panel.subscribe("<http://phone.test:1400/event>");
  panel.tick();
  assert(panel.jobs.size() == 1);
  expectEvent(panel.jobs.back(), sid, 0, "phone.test", "PLAYING");

  const String next = "https://media.test/next.mp3";
  if (preloaded) {
    panel.setNextTrackUri("http://media.test/queued.mp3");
    assert(panel.m_pendingNext.isEmpty());
  }
  panel.source.running = false;
  panel.source.ended = true;
  if (preloaded) {
    // Decoder EOF can arrive before the buffered tail has finished playing.
    panel.source.backlog = 64;
    panel.setNextTrackUri(next);
    assert(panel.m_pendingNext.isEmpty() && panel.m_nextURI == next);
    panel.source.backlog = 0;
  }
  panel.onTrackEnded();
  assert(!panel.m_castRadioPending);
  if (preloaded) {
    assert(panel.jobs.size() == 1 && panel.m_pendingNext == next);
  } else {
    expectEvent(panel.jobs.back(), sid, 1, "phone.test", "STOPPED");
    panel.onTrackEnded();
    clockMs += 2500;
    panel.loop();
    assert(panel.jobs.size() == 2 && panel.source.started.empty());
    assert(!panel.m_radioSelected && !radio.radioMode && std::strcmp(panel.avtState(), "STOPPED") == 0);

    panel.setNextTrackUri("file:///invalid.mp3");
    assert(panel.m_pendingNext.isEmpty());
    panel.setNextTrackUri(next);
    assert(panel.m_pendingNext == next);
  }

  panel.tick();
  assert(panel.source.started == std::vector<String>{next});
  assert(!panel.m_radioSelected && !radio.radioMode && panel.m_origin == ControlPanel::PlaybackOrigin::Phone);
  const unsigned transitionSequence = preloaded ? 1 : 2;
  assert(panel.jobs.size() == transitionSequence + 1);
  expectEvent(panel.jobs.back(), sid, transitionSequence, "phone.test", "TRANSITIONING");
  panel.source.receivePcm();
  panel.tick();
  expectEvent(panel.jobs.back(), sid, transitionSequence + 1, "phone.test", "PLAYING");

  assert(panel.panelSetRadioMode(true));
  panel.tick();
  assert(radio.radioMode && panel.m_radioSelected && panel.m_origin == ControlPanel::PlaybackOrigin::Radio);
  assert(panel.source.started.size() == 2 && panel.source.started.back() == "http://radio.test/live.mp3");
}

static void testLateNextDoesNotOverrideUserPauseOrStop() {
  for (bool paused : {false, true}) {
    clockMs = 100;
    ControlPanel panel;
    panel.setPlaybackAccess(ControlPanel::PlaybackAccess::Available);
    panel.loop();
    if (paused) panel.pausePlayback();
    else panel.stopPlayback();
    // Simulate a stale EOF flag competing with a user transport command.
    panel.source.ended = panel.source.decoded = true;
    panel.setNextTrackUri("https://media.test/next.mp3");
    panel.tick();
    assert(panel.m_pendingNext.isEmpty() && panel.source.started.empty());
    assert(panel.m_paused == paused && panel.m_userStopped == !paused);
  }
}

static void testRadioOwnsTransportUntilFreshPhoneUri() {
  clockMs = 100;
  RadioCatalog radio;
  ControlPanel panel;
  panel.m_radio = &radio;
  panel.setPlaybackAccess(ControlPanel::PlaybackAccess::Available);
  panel.loop();
  const String sid = panel.subscribe("<http://phone.test:1400/event>");
  panel.tick();

  panel.m_nextURI = "https://media.test/old-next.mp3";
  assert(panel.queueNextTrack());
  panel.setNextTrackUri("https://media.test/old-following.mp3");
  assert(panel.panelSetRadioMode(true));
  assert(panel.m_radioStartPending && panel.m_pendingNext.isEmpty() && panel.m_nextURI.isEmpty());
  assert(panel.jobs.size() == 2);
  const auto& release = panel.jobs.back();
  expectEvent(release, sid, 1, "phone.test", "NO_MEDIA_PRESENT");
  for (const char* field : {"AVTransportURI", "CurrentTrackURI", "NextAVTransportURI", "CurrentTransportActions"}) {
    assert(release.request.find(std::string("&lt;") + field + " val=&quot;&quot;/&gt;") != String::npos);
  }

  auto staleCommands = [&] {
    const size_t starts = panel.source.started.size();
    assert(panel.soap("SetNextAVTransportURI", "<NextURI>https://media.test/stale.mp3</NextURI>") == 200);
    for (const char* action : {"Play", "Pause", "Stop", "Next", "Previous"}) {
      assert(panel.soap(action) == 200);
    }
    assert(panel.soap("Seek", "<Unit>ABS_TIME</Unit><Target>0:00:12</Target>") == 500);
    assert(panel.m_server.responseBody.find("<errorCode>710</errorCode>") != String::npos);
    assert(panel.m_radioSelected && panel.source.started.size() == starts);
    assert(panel.m_pendingNext.isEmpty() && panel.m_nextURI.isEmpty());
    assert(panel.soap("GetTransportInfo") == 200);
    assert(panel.m_server.responseBody.find("<CurrentTransportState>NO_MEDIA_PRESENT</CurrentTransportState>") != String::npos);
    assert(panel.soap("GetMediaInfo") == 200);
    assert(panel.m_server.responseBody.find("<NrTracks>0</NrTracks>") != String::npos);
    assert(panel.m_server.responseBody.find("<CurrentURI></CurrentURI>") != String::npos);
    assert(panel.soap("GetCurrentTransportActions") == 200);
    assert(panel.m_server.responseBody.find("<Actions></Actions>") != String::npos);
  };
  staleCommands();  // Radio has been selected but has yet to claim the decoder.
  assert(panel.m_radioStartPending);
  panel.tick();
  panel.source.receivePcm();
  panel.tick();
  staleCommands();  // Radio is already audible.
  assert(panel.source.running && !panel.m_paused && !panel.m_userStopped);

  const String station = "http://radio.test/live.mp3";
  assert(panel.source.started == std::vector<String>{station});
  assert(panel.panelSetRadioMode(true));
  panel.tick();
  assert(panel.source.started.size() == 2 && panel.source.started.back() == station && panel.jobs.size() == 2);

  panel.source.running = panel.source.pending = false;
  panel.source.failed = true;
  panel.tick();
  assert(panel.m_radioRetryPending);
  staleCommands();
  assert(panel.m_radioRetryPending);

  const String newTrack = "https://media.test/new.mp3?a=1&b=2";
  assert(panel.soap("SetAVTransportURI", "<CurrentURI>https://media.test/new.mp3?a=1&amp;b=2</CurrentURI>") == 200);
  assert(!panel.m_radioSelected && !radio.radioMode && !panel.m_radioRetryPending);
  assert(panel.m_origin == ControlPanel::PlaybackOrigin::Phone && panel.source.started.back() == newTrack);
  assert(panel.jobs.size() == 3);
  expectEvent(panel.jobs.back(), sid, 2, "phone.test", "TRANSITIONING");
  panel.source.receivePcm();
  clockMs += 1500;
  panel.loop();
  assert(panel.source.started.size() == 3 && panel.source.started.back() == newTrack);
  expectEvent(panel.jobs.back(), sid, 3, "phone.test", "PLAYING");
}

static void testRadioRecoversFromDecoderStall(bool localOutput) {
  clockMs = UINT32_MAX - 3000;
  RadioCatalog radio;
  Player player;
  ControlPanel panel;
  panel.m_radio = &radio;
  panel.m_player = localOutput ? &player : nullptr;
  panel.setPlaybackAccess(ControlPanel::PlaybackAccess::Available);
  assert(panel.panelSetRadioMode(true));
  panel.loop();
  assert(panel.m_radioOpening && panel.source.started.size() == 1);
  panel.source.receivePcm();
  panel.loop();
  assert(!panel.m_radioOpening);

  panel.source.backlog = 4608;
  player.output.playing = true;
  clockMs += (localOutput ? 3500 : 6000) - 1;
  panel.loop();
  assert(!panel.m_radioRetryPending);
  ++clockMs;
  panel.loop();
  assert(!panel.m_radioRetryPending);

  if (localOutput) {
    player.output.playing = false;
    player.output.pendingBytes = 4;
    panel.loop();
    assert(!panel.m_radioRetryPending);
    player.output.pendingBytes = 0;
    panel.source.failed = true;
    panel.loop();  // A failed connection can still drain its queued PCM.
    assert(!panel.m_radioRetryPending);
    panel.source.failed = false;
  } else {
    panel.source.backlog = 0;
  }
  panel.loop();  // Local playback is silent and waiting to refill, regardless of residual frames.
  assert(panel.m_radioRetryPending && !panel.source.isRunning());
  clockMs += 299;
  panel.loop();
  assert(panel.source.started.size() == 1);
  ++clockMs;
  panel.loop();
  assert(panel.m_radioOpening && panel.source.connectionPending());
  assert(panel.source.started.size() == 2 && panel.source.started[0] == panel.source.started[1]);

  panel.loop();
  clockMs += 11999;
  panel.loop();
  assert(!panel.m_radioRetryPending && panel.source.connectionPending());
  ++clockMs;
  panel.loop();
  assert(panel.m_radioRetryPending && !panel.source.connectionPending());
}

static void openRadio(ControlPanel& panel, RadioCatalog& radio, Player& player) {
  clockMs = UINT32_MAX - 100;
  panel.m_radio = &radio;
  panel.m_player = &player;
  panel.source.kind = Source::StreamKind::Live;
  panel.setPlaybackAccess(ControlPanel::PlaybackAccess::Available);
  assert(panel.panelSetRadioMode(true));
  panel.loop();
  panel.source.receivePcm();
  panel.loop();
}

static void testRadioDrain(bool wifi, bool progresses) {
  ControlPanel panel;
  RadioCatalog radio;
  Player player;
  openRadio(panel, radio, player);
  panel.source.backlog = player.output.pendingBytes = 128;
  player.output.playing = true;
  if (wifi) {
    panel.setPlaybackAccess(ControlPanel::PlaybackAccess::Offline);
    panel.setPlaybackAccess(ControlPanel::PlaybackAccess::Available);
  } else {
    panel.source.running = false;
    panel.source.failed = true;
  }
  auto awaitingOutput = [&]() {
    return wifi ? panel.m_playbackRecovery == ControlPanel::PlaybackRecovery::Waiting
                : !panel.m_radioRetryPending;
  };
  panel.loop();
  assert(awaitingOutput());
  clockMs += 3499;
  if (progresses) {
    panel.source.backlog = player.output.pendingBytes = 64;
    panel.source.lastOutputPcm = millis();
  }
  panel.loop();
  assert(awaitingOutput());
  ++clockMs;
  panel.loop();
  if (progresses) {
    assert(awaitingOutput());
    panel.source.backlog = player.output.pendingBytes = 0;
    player.output.playing = false;
    panel.loop();
  }
  assert(!awaitingOutput());
  if (wifi) {
    assert(panel.source.resumes == 1 && panel.source.started.size() == 1);
    assert(panel.m_playbackRecovery == ControlPanel::PlaybackRecovery::Reopening);
  } else {
    assert(panel.m_radioRetryAt == millis() + 300);
  }
}

static void testRadioBackoff(bool continuous) {
  ControlPanel panel;
  RadioCatalog radio;
  Player player;
  openRadio(panel, radio, player);
  for (uint32_t delay : {300u, 1500u, 4000u}) {
    panel.source.running = false;
    panel.source.failed = true;
    panel.loop();
    const auto opens = panel.source.started.size();
    assert(panel.m_radioRetryPending && panel.m_radioRetryAt == millis() + delay);
    clockMs += delay - 1;
    panel.loop();
    assert(panel.source.started.size() == opens);
    ++clockMs;
    panel.loop();
    assert(panel.source.started.size() == opens + 1);
    panel.source.receivePcm();
    panel.loop();
    if (continuous && delay == 4000) {
      // A 2.5 s gap starts a new stability interval even after PCM resumes.
      clockMs += 2500;
      panel.source.lastPcm = millis();
      panel.loop();
      assert(panel.m_radioRetryCount == 3);
      for (int sample = 0; sample < 29; ++sample) {
        clockMs += 1000;
        panel.source.lastPcm = millis();
        panel.loop();
      }
      clockMs += 999;
      panel.source.lastPcm = millis();
      panel.loop();
      assert(panel.m_radioRetryCount == 3);
      ++clockMs;
      panel.source.lastPcm = millis();
      panel.loop();
      assert(panel.m_radioRetryCount == 0);
    } else {
      clockMs += 2100;
      panel.source.lastPcm = millis();
      panel.loop();
    }
  }
  panel.source.running = false;
  panel.source.failed = true;
  panel.loop();
  if (continuous) assert(panel.m_radioRetryPending && panel.m_radioRetryAt == millis() + 300);
  else assert(panel.m_radioFailed && panel.m_userStopped && !panel.m_radioRetryPending);
}

static void testCancelRadioRecovery() {
  for (bool wifi : {false, true}) {
    for (bool reopening : {false, true}) {
      for (int action = 0; action < 3; ++action) {
        ControlPanel panel;
        RadioCatalog radio;
        Player player;
        openRadio(panel, radio, player);
        if (wifi) {
          panel.source.backlog = player.output.pendingBytes = 128;
          panel.setPlaybackAccess(ControlPanel::PlaybackAccess::Offline);
          panel.setPlaybackAccess(ControlPanel::PlaybackAccess::Available);
        } else {
          panel.source.running = false;
          panel.source.failed = true;
        }
        panel.loop();
        assert(wifi ? panel.panelPlaybackRecovering() : panel.m_radioRetryPending);
        if (reopening) {
          clockMs += 300;
          panel.source.backlog = player.output.pendingBytes = 0;
          panel.loop();
          assert(panel.m_radioOpening && panel.source.connectionPending());
        }
        const auto opens = panel.source.started.size();
        const auto resumes = panel.source.resumes;
        if (action == 0) panel.stopPlayback();
        if (action == 1) {
          assert(panel.panelSelectRadio("other"));
          panel.loop();
          assert(panel.source.started.back() == "http://radio.test/other.mp3");
        }
        if (action == 2)
          assert(panel.soap("SetAVTransportURI", "<CurrentURI>http://phone.test/new.mp3</CurrentURI>") == 200);
        clockMs += 4001;
        panel.loop();
        assert(!panel.m_radioRetryPending && !panel.panelPlaybackRecovering());
        assert(panel.source.started.size() == opens + (action != 0) && panel.source.resumes == resumes);
      }
    }
  }
}

enum class CastWaitOutcome { StartRadio, NextTrack, Stop, Pause };

struct RadioReturnFixture {
  static constexpr const char* PhoneTrack = "https://media.test/phone.mp3";
  Settings settings;
  RadioCatalog radio;
  Player player;
  ControlPanel panel;

  RadioReturnFixture() {
    clockMs = UINT32_MAX - 1000;
    panel.m_radio = &radio;
    panel.m_set = &settings;
    panel.m_player = &player;
    panel.setPlaybackAccess(ControlPanel::PlaybackAccess::Available);
    panel.loop();
  }

  void startRadio(bool producesOutput = true) {
    panel.source.kind = Source::StreamKind::Live;
    assert(panel.panelSelectRadio("other"));
    panel.loop();
    panel.source.receivePcm();
    player.output.playing = producesOutput;
    if (!producesOutput) panel.source.lastOutputPcm = 0;
    panel.loop();
  }

  void playCast(const String& url = PhoneTrack) {
    assert(panel.soap("SetAVTransportURI", "<CurrentURI>" + url + "</CurrentURI>") == 200);
    panel.source.kind = Source::StreamKind::Finite;
    panel.source.receivePcm();
    player.output.playing = true;
    panel.loop();
    assert(!panel.m_radioSelected && !radio.radioMode && panel.source.started.back() == url);
  }

  void finishCast() {
    panel.source.running = false;
    panel.source.ended = true;
    player.output.playing = false;
    panel.onTrackEnded();
  }

  void advance(uint32_t milliseconds) {
    clockMs += milliseconds;
    panel.loop();
  }
};

static void testConfiguredCastWait(CastWaitOutcome outcome) {
  RadioReturnFixture fixture;
  auto& panel = fixture.panel;
  auto& radio = fixture.radio;
  fixture.settings.castRadioDelay = 2;
  fixture.startRadio();
  fixture.playCast();
  assert(!panel.m_castRadioPending && panel.source.started.size() == 2);
  fixture.finishCast();
  assert(panel.m_castRadioPending);

  fixture.advance(1999);
  assert(panel.m_castRadioPending && !panel.m_radioSelected && panel.source.started.size() == 2);
  panel.onTrackEnded();  // A repeated completion cannot extend the wait.
  if (outcome == CastWaitOutcome::NextTrack) {
    assert(panel.soap("SetNextAVTransportURI", "<NextURI>https://media.test/next.mp3</NextURI>") == 200);
  } else if (outcome == CastWaitOutcome::Stop) {
    assert(panel.soap("Stop") == 200);
  } else if (outcome == CastWaitOutcome::Pause) {
    assert(panel.soap("Pause") == 200);
  }
  fixture.advance(1);
  assert(!panel.m_castRadioPending);
  if (outcome == CastWaitOutcome::StartRadio) {
    assert(panel.m_radioSelected && radio.radioMode && radio.selectedId() == "other");
    assert(panel.source.started.size() == 3 && panel.source.started.back() == radio.other.url);
    fixture.advance(2000);
    assert(panel.source.started.size() == 3);
  } else {
    assert(!panel.m_radioSelected && !radio.radioMode);
    if (outcome == CastWaitOutcome::NextTrack) {
      assert(panel.source.started.size() == 3 && panel.source.started.back() == "https://media.test/next.mp3");
      panel.source.receivePcm();
      panel.loop();
      fixture.finishCast();
      assert(panel.m_castRadioPending);
      fixture.advance(2000);
      assert(panel.m_radioSelected && panel.source.started.back() == radio.other.url);
    } else {
      assert(panel.source.started.size() == 2);
      assert(panel.m_paused == (outcome == CastWaitOutcome::Pause));
      assert(panel.m_userStopped == (outcome == CastWaitOutcome::Stop));
    }
  }
}

static void testRadioReturnEligibility() {
  enum class Initial { Phone, RadioOpening, RadioStopped, ManuallySelectedPhone, Disabled };
  for (auto initial : {Initial::Phone, Initial::RadioOpening, Initial::RadioStopped,
                       Initial::ManuallySelectedPhone, Initial::Disabled}) {
    RadioReturnFixture fixture;
    auto& panel = fixture.panel;
    if (initial != Initial::Phone) fixture.startRadio(initial != Initial::RadioOpening);
    if (initial == Initial::RadioStopped) panel.stopPlayback();
    if (initial == Initial::ManuallySelectedPhone) assert(panel.panelSetRadioMode(false));
    if (initial == Initial::Disabled) fixture.settings.castRadioDelay = 0;
    fixture.playCast();
    fixture.finishCast();
    const auto starts = panel.source.started.size();
    assert(!panel.m_castRadioPending);
    fixture.advance(11000);
    assert(!panel.m_radioSelected && panel.source.started.size() == starts);
  }
}

static void testRadioReturnCancellation() {
  enum class Change { SameMode, EditedStation, DeletedStation, FailedStream };
  for (auto change : {Change::SameMode, Change::EditedStation, Change::DeletedStation, Change::FailedStream}) {
    RadioReturnFixture fixture;
    auto& panel = fixture.panel;
    fixture.startRadio();
    fixture.playCast();
    if (change == Change::SameMode) assert(panel.panelSetRadioMode(false));
    if (change == Change::FailedStream) {
      panel.source.running = false;
      panel.source.failed = true;
      fixture.player.output.playing = false;
      panel.loop();
    } else {
      fixture.finishCast();
      assert(panel.m_castRadioPending == (change != Change::SameMode));
      if (change == Change::EditedStation) fixture.radio.other.url = "https://radio.test/replacement.mp3";
      if (change == Change::DeletedStation) fixture.radio.otherAvailable = false;
    }
    fixture.advance(10000);
    assert(!panel.m_radioSelected && !panel.m_castRadioPending && panel.source.started.size() == 2);
  }
}

static void testRadioReturnAfterPhoneHandover() {
  RadioReturnFixture fixture;
  auto& panel = fixture.panel;
  fixture.startRadio();
  panel.m_server.remoteAddress = IPAddress(192, 168, 0, 21);
  fixture.playCast();
  panel.m_server.remoteAddress = IPAddress(192, 168, 0, 22);
  const String second = "https://media.test/other-phone.mp3";
  fixture.playCast(second);
  const auto generation = panel.source.generation();
  const auto notifications = panel.jobs.size();
  assert(!panel.panelPrevious() && !panel.panelNext());
  assert(panel.source.isRunning() && panel.source.generation() == generation &&
         panel.jobs.size() == notifications);

  const String third = "https://media.test/next.mp3";
  assert(panel.soap("SetNextAVTransportURI", "<NextURI>" + third + "</NextURI>") == 200);
  assert(panel.panelNext());
  panel.loop();
  assert(panel.source.started.back() == third);
  panel.source.receivePcm();
  fixture.advance(100);
  assert(panel.panelPrevious() && panel.source.started.back() == second);
  panel.source.receivePcm();
  fixture.advance(100);
  assert(panel.soap("Pause") == 200);
  fixture.advance(10000);
  assert(panel.m_paused && !panel.m_castRadioPending && !panel.m_radioSelected);
  assert(panel.soap("Play") == 200 && !panel.m_paused);
  fixture.finishCast();
  assert(panel.m_castRadioPending);
  fixture.advance(10000);
  assert(panel.m_radioSelected && panel.source.started.back() == fixture.radio.other.url);
}

static void testRestoreSomaFmStation() {
  RadioReturnFixture fixture;
  auto& panel = fixture.panel;
  const String station = "https://ice.somafm.com/groovesalad";
  panel.m_server.remoteAddress = IPAddress(192, 168, 0, 21);
  assert(panel.soap("SetAVTransportURI", "<CurrentURI>" + station + "</CurrentURI>") == 200);
  panel.loop();
  panel.source.kind = Source::StreamKind::Live;
  panel.source.receivePcm();
  fixture.player.output.playing = true;
  panel.loop();
  assert(panel.hasRadioCast());
  fixture.playCast();
  fixture.finishCast();
  fixture.advance(9999);
  assert(!panel.m_radioSelected && panel.m_castRadioPending);
  fixture.advance(1);
  assert(panel.m_radioSelected && !panel.hasRadioCast() && panel.source.started.back() == station);
  assert(panel.panelNext());
  panel.loop();
  assert(panel.m_radioSelected && panel.source.started.back() != station);
}

static void testLiveRadioCastDetection() {
  RadioReturnFixture fixture;
  auto& panel = fixture.panel;
  auto& radio = fixture.radio;
  const String stream = "https://radio.test/live";
  panel.m_server.remoteAddress = IPAddress(192, 168, 0, 21);
  fixture.playCast(stream);
  const auto generation = panel.source.generation();
  panel.source.duration = 0;
  panel.source.position = 1;
  panel.source.kind = Source::StreamKind::Unknown;
  panel.loop();
  assert(!panel.m_radioSelected && radio.count() == 2);
  panel.source.kind = Source::StreamKind::Finite;
  panel.loop();
  assert(!panel.m_radioSelected && radio.count() == 2);
  panel.source.kind = Source::StreamKind::Live;
  panel.source.duration = 60;
  panel.loop();
  assert(!panel.m_radioSelected && radio.count() == 2);
  panel.source.duration = 0;
  panel.source.position = 0;
  panel.loop();
  assert(!panel.m_radioSelected && radio.count() == 2);
  panel.source.position = 1;
  panel.source.stationName = "Official live station";
  panel.loop();
  assert(panel.hasRadioCast() && radio.radioMode && radio.count() == 3);
  assert(radio.added.name == panel.source.stationName && radio.added.url == stream);
  assert(panel.source.managedLive && panel.source.generation() == generation &&
         panel.source.started == std::vector<String>{stream});
}

static void testLiveDetectionPreservesPreloadedTrack() {
  RadioReturnFixture fixture;
  auto& panel = fixture.panel;
  const String live = "https://radio.test/live";
  const String next = "https://media.test/next.mp3";
  fixture.playCast(live);
  assert(panel.soap("SetNextAVTransportURI", "<NextURI>" + next + "</NextURI>") == 200);
  panel.source.kind = Source::StreamKind::Live;
  panel.source.duration = 0;
  panel.source.position = 1;
  panel.loop();
  assert(!panel.m_radioSelected && fixture.radio.count() == 2 && panel.m_nextURI == next);
  assert(panel.panelNext());
  panel.loop();
  assert(panel.source.started == (std::vector<String>{live, next}));
}

static void testMultipleGenaSubscribers() {
  clockMs = UINT32_MAX - 300;
  ControlPanel panel;
  panel.setPlaybackAccess(ControlPanel::PlaybackAccess::Available);
  panel.loop();
  const char* firstCallback = "<http://first.test:1400/event>";
  const String first = panel.subscribe(firstCallback);
  const String second = panel.subscribe("<http://second.test:1400/event>");
  assert(first != second);
  panel.tick();
  assert(panel.jobs.size() == 2);
  expectEvent(panel.jobs[0], first, 0, "first.test", "PLAYING");
  expectEvent(panel.jobs[1], second, 0, "second.test", "PLAYING");
  panel.tick();
  assert(panel.sendEventLastChange("STOPPED") && panel.sendEventLastChange("PLAYING"));
  assert(panel.jobs.size() == 6);
  expectEvent(panel.jobs[2], first, 1, "first.test", "STOPPED");
  expectEvent(panel.jobs[3], second, 1, "second.test", "STOPPED");
  expectEvent(panel.jobs[4], first, 2, "first.test", "PLAYING");
  expectEvent(panel.jobs[5], second, 2, "second.test", "PLAYING");

  const String third = panel.subscribe("<http://third.test:1400/event>");
  const String fourth = panel.subscribe("<http://fourth.test:1400/event>");
  assert(panel.request(HTTP_SUBSCRIBE, {}, "<http://fifth.test:1400/event>") == 503);
  panel.m_server.path = "/RenderingControl/Event";
  assert(panel.request(HTTP_UNSUBSCRIBE, first) == 412);
  const String rc = panel.subscribe(firstCallback);
  panel.tick();
  const auto& rcEvent = panel.jobs.back();
  assert(rc != first && rcEvent.idx == 1 && rcEvent.initial);
  assert(rcEvent.request.find("val=&quot;55&quot;") != String::npos);
  panel.m_server.path = "/AVTransport/Event";

  const String replacement = panel.subscribe(firstCallback);
  assert(replacement != first && panel.request(HTTP_SUBSCRIBE, first) == 412);
  assert(panel.request(HTTP_SUBSCRIBE, second) == 200);
  clockMs += 1000;
  assert(panel.request(HTTP_SUBSCRIBE, replacement) == 200);
  assert(panel.m_server.outgoing.at("TIMEOUT") == "Second-1800");
  clockMs += 1800000 - 1000;
  assert(panel.request(HTTP_SUBSCRIBE, replacement) == 200);
  for (const auto& expired : {second, third, fourth}) {
    assert(panel.request(HTTP_SUBSCRIBE, expired) == 412);
  }
  const String newcomer = panel.subscribe("<http://fifth.test:1400/event>");
  assert(panel.request(HTTP_UNSUBSCRIBE, newcomer) == 200);
  assert(panel.request(HTTP_SUBSCRIBE, replacement) == 200);
  const String another = panel.subscribe("<http://new.test:1400/event>");
  panel.m_src = nullptr;
  panel.setPlaybackAccess(ControlPanel::PlaybackAccess::Offline);
  panel.setPlaybackAccess(ControlPanel::PlaybackAccess::Available);
  panel.loop();
  assert(panel.request(HTTP_SUBSCRIBE, replacement) == 412);
  assert(panel.request(HTTP_UNSUBSCRIBE, another) == 412);
}

static void testGenaFailedSubscriberIsIsolated() {
  clockMs = 100;
  ControlPanel panel;
  panel.failedNotifySlot = 0;
  panel.setPlaybackAccess(ControlPanel::PlaybackAccess::Available);
  panel.loop();
  const String failing = panel.subscribe("<http://unreachable.test:1400/event>");
  const String healthy = panel.subscribe("<http://phone.test:1400/event>");
  const uint32_t healthyGeneration = panel.m_subGeneration[3];
  panel.tick();
  panel.tick();
  assert(panel.jobs.size() == 2 && panel.m_sub[0].needInitial && panel.m_sub[0].seq == 0);
  panel.source.running = false;
  panel.source.ended = true;
  panel.onTrackEnded();
  assert(panel.jobs.size() == 3 && panel.m_stopSent);
  expectEvent(panel.jobs.back(), healthy, 1, "phone.test", "STOPPED");

  panel.failedNotifySlot = -1;
  clockMs = panel.m_sub[0].retryAt - 1;
  panel.loop();
  assert(panel.jobs.size() == 3);
  ++clockMs;
  panel.loop();
  assert(panel.jobs.size() == 4);
  expectEvent(panel.jobs.back(), failing, 0, "unreachable.test", "STOPPED");
  panel.tick();
  assert(panel.jobs.size() == 4 && panel.m_subGeneration[3] == healthyGeneration);
  assert(panel.m_sub[3].seq == 2 && panel.m_sub[0].failures == 0);
}

static void testReconnect(bool fastSameIp) {
  // Run the retry delay across millis() rollover in the same-IP case.
  clockMs = fastSameIp ? UINT32_MAX - 700 : 100;
  WiFi.address = IPAddress(192, 168, 0, 5);
  ControlPanel panel;
  panel.setPlaybackAccess(ControlPanel::PlaybackAccess::Available);
  panel.tick();
  assert(panel.m_ssdpAddress == IPAddress() && panel.m_udpUpnp.attempts == 1);
  const unsigned stopsAfterFirstBind = panel.m_udpUpnp.stops;

  const String oldSid = panel.subscribe("<http://first.test:1400/event>");
  const auto oldGeneration = panel.m_subGeneration[0].load();
  panel.tick();
  panel.tick();
  assert(panel.m_subGeneration[0] == oldGeneration);
  assert(!panel.m_udpUpnp.allocated);
  for (unsigned tick = 2; tick < 9; ++tick) panel.tick();
  assert(panel.m_udpUpnp.attempts == 1 && panel.m_udpUpnp.stops == stopsAfterFirstBind);
  panel.tick();
  assert(panel.m_udpUpnp.attempts == 2 && panel.m_subGeneration[0] == oldGeneration);
  assert(panel.request(HTTP_SUBSCRIBE, oldSid) == 200);
  assert(panel.jobs.size() == 1);
  expectEvent(panel.jobs.back(), oldSid, 0, "first.test", "PLAYING");

  if (!fastSameIp) WiFi.online = false;
  panel.source.backlog = 64;
  // refreshNetworkServices uses this explicit transition even for fast same-IP reconnects.
  panel.setPlaybackAccess(ControlPanel::PlaybackAccess::Offline);
  panel.tick();
  assert(panel.source.suspends == 1 && panel.source.suspended);
  assert(panel.m_subGeneration[0] == oldGeneration + 1);
  assert(panel.jobs.front().generation != panel.m_subGeneration[0]);
  assert(panel.request(HTTP_SUBSCRIBE, oldSid) == 412);

  WiFi.online = true;
  if (!fastSameIp) WiFi.address = IPAddress(192, 168, 0, 8);
  panel.setPlaybackAccess(ControlPanel::PlaybackAccess::Available);
  panel.tick();
  assert(panel.m_ssdpAddress == IPAddress() && panel.m_udpUpnp.attempts == 3);
  assert(!panel.source.resumes && panel.panelPlaybackRecovering());
  const String freshSid = panel.subscribe("<http://second.test:1400/event>");
  const auto freshGeneration = panel.m_subGeneration[0].load();
  assert(freshSid != oldSid && panel.request(HTTP_UNSUBSCRIBE, oldSid) == 412);
  panel.tick();
  assert(panel.m_subGeneration[0] == freshGeneration && panel.jobs.size() == 2);
  expectEvent(panel.jobs.back(), freshSid, 0, "second.test", "PLAYING");

  panel.source.backlog = 0;
  panel.tick();
  assert(panel.source.resumes == 1 && panel.source.resumedUri == panel.m_lastURI);
  assert(panel.panelPlaybackRecovering());
  expectEvent(panel.jobs.back(), freshSid, 1, "second.test", "TRANSITIONING");
  panel.source.receivePcm();
  panel.tick();
  assert(!panel.panelPlaybackRecovering() && panel.jobs.size() == 4);
  expectEvent(panel.jobs.back(), freshSid, 2, "second.test", "PLAYING");

  panel.m_udpUpnp.allowBind = true;
  for (unsigned tick = 3; tick < 9; ++tick) panel.tick();
  assert(panel.m_udpUpnp.sent.empty() && panel.m_udpUpnp.attempts == 3);
  panel.tick();
  assert(panel.m_udpUpnp.sent.size() == SsdpPacketsPerRound && panel.m_udpUpnp.attempts == 4);
  assert(panel.m_ssdpAddress == WiFi.localIP() && panel.m_udpUpnp.allocated);
  assert(panel.m_subGeneration[0] == freshGeneration);
  assert(panel.request(HTTP_SUBSCRIBE, freshSid) == 200 && panel.m_sub[0].seq == 3);
}

enum class InterruptedPlayback { RecentFailure, OldFailure, Completed, Stopped };

static void testSourceBeforeOffline(InterruptedPlayback previous) {
  clockMs = 300;
  ControlPanel panel;
  panel.source.kind = Source::StreamKind::Live;
  panel.setPlaybackAccess(ControlPanel::PlaybackAccess::Available);
  panel.tick();
  if (previous == InterruptedPlayback::Stopped) {
    panel.stopPlayback();
  } else {
    panel.source.running = false;
    panel.source.ended = previous == InterruptedPlayback::Completed;
    panel.source.failed = !panel.source.ended;
    // The recent case has 800 ms of elapsed time, across millis() rollover.
    panel.source.lastPcm = previous == InterruptedPlayback::OldFailure ? clockMs - 1600 : clockMs - 800;
  }

  panel.tick();  // Let the available-state playback poll see the failure first.
  assert(!panel.source.suspends && !panel.source.resumes);

  panel.setPlaybackAccess(ControlPanel::PlaybackAccess::Offline);
  panel.setPlaybackAccess(ControlPanel::PlaybackAccess::Available);
  panel.tick();
  const auto expectedResumes = previous == InterruptedPlayback::RecentFailure ? 1u : 0u;
  assert(panel.source.suspends == expectedResumes);
  assert(panel.source.resumes == expectedResumes);
  if (expectedResumes) {
    assert(panel.source.resumedUri == panel.m_lastURI && panel.panelPlaybackRecovering());
    panel.source.receivePcm();
    panel.tick();
    assert(!panel.panelPlaybackRecovering() && std::strcmp(panel.avtState(), "PLAYING") == 0);
  }
}

static void testDeviceOwnedPlaylist(bool restoreRadio) {
  ControlPanel panel;
  RadioCatalog radio;
  Settings settings;
  settings.castRadioDelay = 8;
  panel.m_radio = &radio;
  panel.m_set = &settings;
  panel.setPlaybackAccess(ControlPanel::PlaybackAccess::Available);
  assert(panel.panelSelectRadio("other"));
  panel.loop();
  panel.source.kind = Source::StreamKind::Live;
  panel.source.receivePcm();
  panel.loop();
  const String station = radio.other.url;

  const String first = "http://media.test/first.wav";
  const String second = "http://media.test/second.wav";
  const String third = "http://media.test/third.wav";
  const String playlist = "http://media.test/mix.M3U?sig=1";
  MusicPlaylist::suppliedTracks = {{first, "First"}, {second, "Second"}, {third, "Third"}};
  assert(panel.soap("SetAVTransportURI", "<CurrentURI>" + playlist + "</CurrentURI>") == 200);
  assert(panel.soap("Play") == 200 && panel.source.started == std::vector<String>{station});
  assert(panel.soap("GetTransportInfo") == 200);
  assert(panel.m_server.responseBody.indexOf("<CurrentTransportState>TRANSITIONING</CurrentTransportState>") >= 0);
  assert(panel.soap("SetNextAVTransportURI", "<NextURI>http://media.test/legacy.wav</NextURI>") == 200);
  finishPlaylistTask();
  panel.tick();

  assert(panel.source.started == (std::vector<String>{station, first}));
  panel.source.kind = Source::StreamKind::Finite;
  assert(panel.soap("GetMediaInfo") == 200);
  assert(panel.m_server.responseBody.indexOf("<NrTracks>3</NrTracks>") >= 0);
  assert(panel.m_server.responseBody.find("<CurrentURI>" + playlist + "</CurrentURI>") != String::npos);
  assert(panel.m_server.responseBody.find("<NextURI>" + second + "</NextURI>") != String::npos);
  assert(panel.m_nextURI.isEmpty());

  auto completeTrack = [&]() {
    panel.source.running = false;
    panel.source.ended = true;
    panel.onTrackEnded();
    panel.onTrackEnded();
  };
  panel.source.receivePcm();
  panel.tick();
  completeTrack();
  assert(panel.m_playlistAdvancePending && !panel.m_castRadioPending);
  panel.tick();
  assert(panel.source.started == (std::vector<String>{station, first, second}));
  assert(panel.soap("GetPositionInfo") == 200);
  assert(panel.m_server.responseBody.indexOf("<Track>2</Track>") >= 0);
  assert(panel.m_server.responseBody.find("<TrackURI>" + second + "</TrackURI>") != String::npos);

  panel.source.receivePcm();
  assert(panel.soap("Pause") == 200 && panel.m_paused);
  assert(panel.soap("Next") == 200 && !panel.m_paused && panel.source.started.back() == third);
  assert(panel.soap("Previous") == 200 && panel.source.started.back() == second);
  panel.source.receivePcm();
  panel.tick();
  panel.setPlaybackAccess(ControlPanel::PlaybackAccess::Offline);
  panel.setPlaybackAccess(ControlPanel::PlaybackAccess::Available);
  panel.tick();
  assert(panel.source.resumedUri == second && panel.m_playlistIndex == 1);
  panel.source.receivePcm();
  panel.tick();

  panel.source.running = false;
  panel.source.failed = true;
  panel.tick();
  assert(panel.source.started.back() == third && panel.m_playlistIndex == 2 && !panel.m_castRadioPending);
  panel.source.receivePcm();
  panel.tick();
  completeTrack();
  assert(panel.m_castRadioPending);
  if (restoreRadio) {
    clockMs += 8000;
    panel.loop();
    assert(panel.m_radioSelected && panel.source.started.back() == station);
    return;
  }
  assert(panel.soap("Stop") == 200 && !panel.m_castRadioPending);
  const auto count = panel.source.started.size();
  panel.tick();
  assert(panel.source.started.size() == count);
  assert(panel.soap("Play") == 200 && panel.source.started.back() == third && panel.m_playlist.size() == 3);
  assert(panel.soap("SetAVTransportURI", "<CurrentURI>http://media.test/new.wav</CurrentURI>") == 200);
  assert(panel.m_playlist.empty());
}

static void testPlaylistControllerIsolation(bool selectRadio, bool checkRadioEmpty = false) {
  clockMs = 100;
  RadioCatalog radio;
  ControlPanel panel;
  panel.m_radio = &radio;
  panel.setPlaybackAccess(ControlPanel::PlaybackAccess::Available);
  const IPAddress oldPhone(192, 168, 0, 21), newPhone(192, 168, 0, 23);
  const String station = "http://radio.test/live.mp3";
  const String oldTrack = "http://media.test/old.mp3";
  const String playlist = "http://media.test/new.m3u";
  const auto soap = [&](const IPAddress& peer, const char* action, const String& args = {}) {
    panel.m_server.remoteAddress = peer;
    return panel.soap(action, args);
  };
  const auto cast = [&](const IPAddress& peer, const String& uri) {
    return soap(peer, "SetAVTransportURI", "<CurrentURI>" + uri + "</CurrentURI>");
  };
  const auto blocked = [&](const char* action, const String& args = {}) {
    assert(soap(oldPhone, action, args) == 500);
    assert(panel.m_server.responseBody.find("<errorCode>701</errorCode>") != String::npos);
  };

  assert(cast(oldPhone, oldTrack) == 200);
  panel.source.receivePcm();
  panel.tick();
  if (selectRadio) {
    assert(panel.panelSetRadioMode(true));
    panel.tick();
    panel.source.receivePcm();
    panel.tick();
    const auto generation = panel.source.generation();
    for (const char* action : {"Play", "Pause", "Stop"}) assert(soap(oldPhone, action) == 200);
    assert(soap(oldPhone, "SetNextAVTransportURI", "<NextURI>" + oldTrack + "</NextURI>") == 200);
    if (checkRadioEmpty) assert(cast(oldPhone, "") == 200);
    assert(panel.m_radioSelected && panel.m_origin == ControlPanel::PlaybackOrigin::Radio);
    assert(panel.source.generation() == generation && panel.source.running && panel.m_phoneURI == oldTrack);
    assert(soap(oldPhone, "GetPositionInfo") == 200);
    assert(panel.m_server.responseBody.find("<TrackURI></TrackURI>") != String::npos);
  }
  const auto sourceCount = panel.source.started.size();
  MusicPlaylist::suppliedTracks = {{station, "Station as cast"}, {oldTrack, "Second track"}};
  assert(cast(newPhone, playlist) == 200);
  if (!selectRadio) blocked("SetAVTransportURI", "<CurrentURI />");
  for (const char* action : {"Play", "Pause", "Stop", "Next", "Previous"}) blocked(action);
  if (selectRadio) blocked("SetAVTransportURI", "<CurrentURI />");
  blocked("SetNextAVTransportURI", "<NextURI>" + oldTrack + "</NextURI>");
  blocked("Seek", "<Unit>ABS_TIME</Unit><Target>0:00:12</Target>");
  assert(soap(oldPhone, "GetTransportInfo") == 200);
  assert(panel.m_server.responseBody.find("<CurrentTransportState>TRANSITIONING</CurrentTransportState>") != String::npos);
  assert(panel.playlistFetchPending() && !panel.m_playlistFetchPaused && panel.source.started.size() == sourceCount);

  assert(soap(newPhone, "Pause") == 200 && panel.m_playlistFetchPaused);
  assert(soap(newPhone, "Play") == 200 && !panel.m_playlistFetchPaused);
  finishPlaylistTask();
  panel.tick();
  assert(!panel.m_radioSelected && panel.m_origin == ControlPanel::PlaybackOrigin::Phone);
  assert(panel.source.started.size() == sourceCount + 1 && panel.source.started.back() == station);
  assert(panel.m_playlistUri == playlist && panel.m_castOwner == newPhone);

  if (selectRadio) {
    assert(panel.panelSetRadioMode(true));
    panel.tick();
    panel.source.receivePcm();
    const auto generation = panel.source.generation();
    assert(panel.m_radioSelected && panel.source.started.back() == station);
    assert(cast(newPhone, station) == 200 && panel.source.generation() != generation);
    assert(!panel.m_radioSelected && panel.m_origin == ControlPanel::PlaybackOrigin::Phone);
    assert(panel.m_playlist.empty() && panel.m_phoneURI == station && panel.source.started.back() == station);
  }
}

static void testPlaylistStopRestoresRadioEventView() {
  clockMs = 100;
  RadioCatalog radio;
  ControlPanel panel;
  panel.m_radio = &radio;
  panel.setPlaybackAccess(ControlPanel::PlaybackAccess::Available);
  assert(panel.panelSetRadioMode(true));
  panel.tick();
  panel.source.receivePcm();
  const auto generation = panel.source.generation();
  const String sid = panel.subscribe("<http://phone.test:1400/event>");
  panel.tick();
  expectEvent(panel.jobs.back(), sid, 0, "phone.test", "NO_MEDIA_PRESENT");
  assert(panel.soap("SetAVTransportURI", "<CurrentURI>http://media.test/new.m3u</CurrentURI>") == 200);
  expectEvent(panel.jobs.back(), sid, 1, "phone.test", "TRANSITIONING");
  panel.tick();
  assert(panel.soap("Stop") == 200);
  assert(panel.jobs.size() == 3);
  expectEvent(panel.jobs.back(), sid, 2, "phone.test", "NO_MEDIA_PRESENT");
  finishPlaylistTask();
  panel.tick();
  assert(!panel.playlistFetchPending() && panel.m_radioSelected && panel.source.running);
  assert(panel.source.generation() == generation && panel.jobs.size() == 3);
}

static void testPlaylistFetchSupersedesPendingWorker() {
  clockMs = 100;
  ControlPanel panel;
  panel.setPlaybackAccess(ControlPanel::PlaybackAccess::Available);
  const String first = "http://media.test/a.m3u", second = "http://media.test/b.m3u";
  const String latest = "http://media.test/c.m3u", track = "http://media.test/c.mp3";
  const auto cast = [&](const String& uri) {
    return panel.soap("SetAVTransportURI", "<CurrentURI>" + uri + "</CurrentURI>");
  };
  assert(cast(first) == 200 && pendingTasks.size() == 1);
  assert(cast(second) == 200 && pendingTasks.size() == 2);
  assert(cast(latest) == 200 && pendingTasks.size() == 2 && panel.source.started.empty());

  // Even with the first request still blocked, the second finishing releases a slot for C.
  MusicPlaylist::suppliedTracks = {{"http://media.test/b.mp3", "Obsolete"}, {track, "Ignored"}};
  finishPlaylistTask(1);
  panel.tick();
  assert(pendingTasks.size() == 2 && panel.source.started.empty());
  MusicPlaylist::suppliedTracks = {{track, "Current"}, {track, "Encore"}};
  finishPlaylistTask(1);
  panel.tick();
  assert(panel.source.started == std::vector<String>{track} && panel.m_playlistUri == latest);
  panel.source.receivePcm();
  panel.tick();

  MusicPlaylist::suppliedTracks = {{"http://media.test/a.mp3", "Obsolete"}, {track, "Ignored"}};
  finishPlaylistTask();
  panel.tick();
  assert(panel.source.started == std::vector<String>{track} && panel.m_playlistUri == latest);
  assert(!std::strcmp(panel.avtState(), "PLAYING"));
}

static void testCastStartupAndSeek() {
  clockMs = 100;
  ControlPanel panel;
  panel.setPlaybackAccess(ControlPanel::PlaybackAccess::Available);
  const String first = "http://media.test/a.mp3", second = "http://media.test/b.mp3";
  const String latest = "http://media.test/c.mp3", next = "http://media.test/d.mp3";
  for (const auto& uri : {first, second, latest}) {
    assert(panel.soap("SetAVTransportURI", "<CurrentURI>" + uri + "</CurrentURI>") == 200);
    const uint32_t generation = panel.source.generation();
    const uint32_t transition = panel.m_transitionUntil;
    assert(panel.soap("Play") == 200);
    assert(panel.source.generation() == generation && panel.m_transitionUntil == transition);
  }
  assert((panel.source.started == std::vector<String>{first, second, latest}));
  assert(panel.soap("SetNextAVTransportURI", "<NextURI>" + next + "</NextURI>") == 200);
  assert(panel.m_nextURI == next && panel.source.started.size() == 3);
  panel.source.receivePcm();
  panel.tick();
  assert(panel.m_transitionUntil == 0);
  assert(panel.soap("Next") == 200 && panel.source.started.size() == 4 &&
         panel.avtCurrentUri() == next);
  panel.loop();
  assert(panel.source.started.size() == 4 && panel.source.started.back() == next);
  panel.source.receivePcm();
  panel.tick();
  panel.source.seekable = true;
  assert(panel.soap("Seek", "<Unit>REL_TIME</Unit><Target>0:00:12</Target>") == 200);
  assert(panel.source.connectionPending());
  assert(panel.soap("GetPositionInfo") == 200);
  assert(panel.m_server.responseBody.find("<RelTime>0:00:12</RelTime>") != String::npos);
  assert(!std::strcmp(panel.avtState(), "TRANSITIONING"));
  const auto seekGeneration = panel.source.generation();
  assert(panel.soap("Play") == 200 && panel.source.generation() == seekGeneration);
  panel.source.receivePcm();
  panel.tick();
  assert(!std::strcmp(panel.avtState(), "PLAYING"));
  assert(panel.soap("GetPositionInfo") == 200);
  assert(panel.m_server.responseBody.find("<RelTime>0:00:12</RelTime>") != String::npos);
}

static void testPlayingWaitsForLocalWrite() {
  clockMs = 100;
  ControlPanel panel;
  Player player;
  panel.m_player = &player;
  panel.setPlaybackAccess(ControlPanel::PlaybackAccess::Available);
  assert(panel.soap("SetAVTransportURI", "<CurrentURI>http://media.test/a.mp3</CurrentURI>") == 200);
  panel.source.receivePcm();
  player.output.playing = true;
  panel.source.lastOutputPcm = 0;  // Ready to write, but the I²S driver returned zero.
  panel.tick();
  assert(!std::strcmp(panel.avtState(), "TRANSITIONING"));
  assert(!panel.m_lastRunning && panel.m_transitionUntil != 0);
  panel.source.lastOutputPcm = millis();
  panel.tick();
  assert(!std::strcmp(panel.avtState(), "PLAYING"));
  assert(panel.m_lastRunning && panel.m_transitionUntil == 0);
}

static void testFastPhoneFeedback() {
  clockMs = 100;
  ControlPanel panel;
  Player player;
  panel.m_player = &player;
  panel.setPlaybackAccess(ControlPanel::PlaybackAccess::Available);
  panel.loop();
  const String sid = panel.subscribe("<http://phone.test:1400/event>");
  panel.loop();
  assert(panel.soap("SetAVTransportURI", "<CurrentURI>http://media.test/a.mp3</CurrentURI>") == 200);
  expectEvent(panel.jobs.at(1), sid, 1, "phone.test", "TRANSITIONING");

  clockMs += 10;
  panel.source.receivePcm();
  player.output.playing = true;
  panel.source.lastOutputPcm = 0;
  panel.loop();
  assert(panel.jobs.size() == 2);
  panel.source.lastOutputPcm = millis();
  panel.loop();
  expectEvent(panel.jobs.at(2), sid, 2, "phone.test", "PLAYING");
  panel.loop();
  assert(panel.jobs.size() == 3);

  clockMs += 200;
  panel.source.seekable = true;
  assert(panel.soap("Seek", "<Unit>REL_TIME</Unit><Target>0:00:12</Target>") == 200);
  expectEvent(panel.jobs.at(3), sid, 3, "phone.test", "TRANSITIONING");
  assert(panel.soap("GetPositionInfo") == 200);
  assert(panel.m_server.responseBody.find("<RelTime>0:00:12</RelTime>") != String::npos);
  panel.loop();
  assert(panel.jobs.size() == 4);
  panel.source.receivePcm();
  panel.tick();
  expectEvent(panel.jobs.at(4), sid, 4, "phone.test", "PLAYING");

  assert(panel.soap("Pause") == 200);
  panel.loop();
  expectEvent(panel.jobs.at(5), sid, 5, "phone.test", "PAUSED_PLAYBACK");
  panel.loop();
  assert(panel.jobs.size() == 6);
  assert(panel.soap("Stop") == 200);
  expectEvent(panel.jobs.at(6), sid, 6, "phone.test", "STOPPED");
  assert(panel.m_stopSent);
  for (int i = 0; i < 5; ++i) panel.tick();
  assert(panel.jobs.size() == 7);
}

static void testTrackCommitBeforeSoapReply() {
  clockMs = 100;
  ControlPanel panel;
  panel.setPlaybackAccess(ControlPanel::PlaybackAccess::Available);
  panel.m_server.remoteAddress = IPAddress(192, 168, 0, 21);
  panel.loop();
  const String first = "https://media.test/first.mp3";
  const String second = "https://media.test/second.mp3";

  const auto expectSwitch = [&](const char* action, const String& args, const String& target) {
    const auto starts = panel.source.started.size();
    bool replied = false;
    panel.m_server.onSend = [&] {
      replied = true;
      assert(panel.m_server.response == 200);
      assert(panel.source.openDeferred && panel.source.lastPlayDeferred);
      assert(panel.source.started.size() == starts + 1 && panel.source.started.back() == target);
      assert(panel.avtCurrentUri() == target && panel.source.positionSec() == 0);
      assert(panel.source.connectionPending() && !panel.source.running);
    };
    assert(panel.soap(action, args) == 200 && replied && !panel.source.openDeferred);
    panel.m_server.onSend = {};
    assert(panel.soap("GetPositionInfo") == 200);
    assert(panel.m_server.responseBody.find("<RelTime>0:00:00</RelTime>") != String::npos &&
           panel.m_server.responseBody.find("<TrackURI>" + target + "</TrackURI>") != String::npos);
    panel.source.receivePcm();
    panel.tick();
    panel.source.position = 18;
  };

  panel.source.position = 32;
  expectSwitch("SetAVTransportURI", "<CurrentURI>" + first + "</CurrentURI>", first);
  assert(panel.soap("SetNextAVTransportURI", "<NextURI>" + second + "</NextURI>") == 200);
  expectSwitch("Next", {}, second);
  expectSwitch("Previous", {}, first);
  assert(panel.soap("Stop") == 200);
  expectSwitch("Play", {}, first);

  const auto generation = panel.source.generation();
  bool replied = false;
  panel.m_server.onSend = [&] {
    replied = true;
    assert(panel.m_server.response == 500 && panel.source.openDeferred);
    assert(panel.avtCurrentUri() == first && panel.source.positionSec() == 18);
  };
  assert(panel.soap("SetAVTransportURI", "<CurrentURI>file:///invalid.mp3</CurrentURI>") == 500);
  assert(replied && !panel.source.openDeferred && panel.source.generation() == generation);
  panel.m_server.onSend = {};
}

static void measureControlDispatch() {
  using Clock = std::chrono::steady_clock;
  constexpr size_t samples = 50;
  const char* actions[] = {"SetAVTransportURI", "Play", "SetNextAVTransportURI", "Next", "Seek", "GetPositionInfo"};
  std::vector<double> elapsed[std::size(actions)];
  for (size_t sample = 0; sample <= samples; ++sample) {
    ControlPanel panel;
    panel.setPlaybackAccess(ControlPanel::PlaybackAccess::Available);
    const auto run = [&](size_t index, const String& arguments = {}) {
      const auto start = Clock::now();
      const int result = panel.soap(actions[index], arguments);
      const auto duration = std::chrono::duration<double, std::micro>(Clock::now() - start);
      assert(result == 200);
      if (sample) elapsed[index].push_back(duration.count());
    };
    run(0, "<CurrentURI>http://127.0.0.1/a.mp3</CurrentURI>");
    run(1);
    run(2, "<NextURI>http://127.0.0.1/b.mp3</NextURI>");
    run(3);
    panel.loop();
    panel.source.receivePcm();
    panel.source.seekable = true;
    run(4, "<Unit>REL_TIME</Unit><Target>0:00:12</Target>");
    run(5);
  }
  for (size_t index = 0; index < std::size(actions); ++index) {
    auto& values = elapsed[index];
    std::sort(values.begin(), values.end());
    const double median = (values[samples / 2 - 1] + values[samples / 2]) / 2;
    std::printf("host SOAP %s n=%zu median=%.2f us range=[%.2f, %.2f] us\n", actions[index], samples,
                median, values.front(), values.back());
  }

  const String m3u = "#EXTM3U\n#EXTINF:1,First\nfirst.wav\n#EXTINF:1,Second\n../second.mp3\n"
                     "#EXTINF:1,Third\n/third.wav\n";
  const String base = "http://127.0.0.1/music/list.m3u";
  std::vector<double> parseTimes;
  for (size_t sample = 0; sample <= samples; ++sample) {
    MusicPlaylist::Tracks tracks;
    const auto start = Clock::now();
    const auto result = MusicPlaylist::parse(m3u, base, tracks);
    const auto duration = std::chrono::duration<double, std::micro>(Clock::now() - start);
    assert(result == MusicPlaylist::Result::Ok && tracks.size() == 3);
    assert(tracks[0].uri == "http://127.0.0.1/music/first.wav" && tracks[0].title == "First");
    assert(tracks[1].uri == "http://127.0.0.1/second.mp3" && tracks[1].title == "Second");
    assert(tracks[2].uri == "http://127.0.0.1/third.wav" && tracks[2].title == "Third");
    if (sample) parseTimes.push_back(duration.count());
  }
  std::sort(parseTimes.begin(), parseTimes.end());
  const double median = (parseTimes[samples / 2 - 1] + parseTimes[samples / 2]) / 2;
  std::printf("host M3U parse (3 entries, %zu bytes) n=%zu median=%.2f us range=[%.2f, %.2f] us\n",
              m3u.length(), samples, median, parseTimes.front(), parseTimes.back());
}

static void testPlaylistFetchPrecedence() {
  ControlPanel panel;
  panel.setPlaybackAccess(ControlPanel::PlaybackAccess::Available);
  const auto cast = [&](const String& uri) {
    return panel.soap("SetAVTransportURI", "<CurrentURI>" + uri + "</CurrentURI>");
  };
  const String list = "http://media.test/mix.m3u";
  const String newerList = "http://media.test/newer.m3u";
  const String hls = "http://media.test/live.m3u8";
  const String track = "http://media.test/new.wav";
  MusicPlaylist::suppliedTracks = {{track, "New"}, {track, "Encore"}};

  assert(cast(list) == 200 && panel.soap("Stop") == 200);
  finishPlaylistTask();
  panel.tick();
  assert(panel.source.started.empty() && panel.m_playlist.empty());

  assert(cast(list) == 200 && cast(track) == 200);
  finishPlaylistTask();
  panel.tick();
  assert(panel.source.started == std::vector<String>{track} && panel.m_playlist.empty());

  assert(cast(list) == 200 && cast(newerList) == 200);
  finishPlaylistTask();
  panel.tick();
  assert(panel.source.started.size() == 1 && panel.playlistFetchPending());
  finishPlaylistTask();
  panel.tick();
  assert(panel.m_playlistUri == newerList && panel.m_playlist.size() == 2);

  MusicPlaylist::suppliedResult = MusicPlaylist::Result::TooLarge;
  assert(cast(list) == 200);
  finishPlaylistTask();
  panel.tick();
  assert(panel.m_playlistUri == newerList && panel.source.started.size() == 2);

  assert(cast(hls) == 200 && pendingTasks.empty() && panel.source.started.back() == hls);
  MusicPlaylist::suppliedResult = MusicPlaylist::Result::Ok;
  MusicPlaylist::suppliedTracks.resize(1);
  assert(cast(list) == 200);
  assert(panel.soap("SetNextAVTransportURI", "<NextURI>" + track + "</NextURI>") == 200);
  finishPlaylistTask();
  panel.tick();
  assert(panel.source.started.back() == list && panel.m_playlist.empty() && panel.m_nextURI == track);
}

int main(int argc, char** argv) {
  if (argc == 2 && std::strcmp(argv[1], "radio-retry") == 0) {
    testRadioBackoff(false);
    testRadioBackoff(true);
    testCancelRadioRecovery();
    return 0;
  }
  if (argc == 2 && (std::strcmp(argv[1], "radio-server-drain") == 0 ||
                    std::strcmp(argv[1], "radio-wifi-drain") == 0)) {
    const bool wifi = std::strcmp(argv[1], "radio-wifi-drain") == 0;
    testRadioDrain(wifi, true);
    testRadioDrain(wifi, false);
    return 0;
  }
  if (argc == 2) {
    const std::string scenario = argv[1];
    if (scenario == "pending-playlist-owner") { testPlaylistControllerIsolation(false); return 0; }
    if (scenario == "pending-playlist-from-radio") { testPlaylistControllerIsolation(true); return 0; }
    if (scenario == "radio-late-empty-uri") { testPlaylistControllerIsolation(true, true); return 0; }
    if (scenario == "playlist-stop-radio-event") { testPlaylistStopRestoresRadioEventView(); return 0; }
    if (scenario == "superseded-playlist-worker") { testPlaylistFetchSupersedesPendingWorker(); return 0; }
    if (scenario == "cast-startup-seek") { testCastStartupAndSeek(); return 0; }
    if (scenario == "playing-local-write") { testPlayingWaitsForLocalWrite(); return 0; }
    if (scenario == "fast-phone-feedback") { testFastPhoneFeedback(); return 0; }
    if (scenario == "soap-ack-before-track-open") { testTrackCommitBeforeSoapReply(); return 0; }
    if (scenario == "somafm-radio-cast") { testSomaFmRadioCast(); return 0; }
    if (scenario == "radio-return") {
      testRadioReturnEligibility();
      testRadioReturnCancellation();
      testRadioReturnAfterPhoneHandover();
      testRestoreSomaFmStation();
      testDeviceOwnedPlaylist(true);
      return 0;
    }
    if (scenario == "live-cast-detection") {
      testLiveRadioCastDetection();
      testLiveDetectionPreservesPreloadedTrack();
      return 0;
    }
    if (scenario == "measure-control") { measureControlDispatch(); return 0; }
  }
  if (argc == 2) {
    ControlPanel panel;
    panel.m_name = "LanDeck <客厅> & \"音响\"";
    panel.m_server.path = argv[1];
    if (panel.m_server.path == "/desc.xml") panel.handleDesc();
    else panel.handleSCPD();
    assert(panel.m_server.response == 200);
    std::fputs(panel.m_server.responseBody.c_str(), stdout);
    return 0;
  }
  testPlaybackFeedback();
  testSsdpCadence();
  testSsdpRestartsAfterSameIpDisconnect();
  testSsdpSearch();
  testSsdpSendFailuresRebindOnlyDiscovery();
  testMultipleGenaSubscribers();
  testGenaFailedSubscriberIsIsolated();
  testSoapTransportUris();
  testSomaFmRadioCast();
  testCastHandover();
  testPhoneTrackNavigation();
  testDeviceOwnedPlaylist(false);
  testDeviceOwnedPlaylist(true);
  testPlaylistControllerIsolation(false);
  testPlaylistControllerIsolation(true, true);
  testPlaylistStopRestoresRadioEventView();
  testPlaylistFetchSupersedesPendingWorker();
  testCastStartupAndSeek();
  testPlayingWaitsForLocalWrite();
  testFastPhoneFeedback();
  testTrackCommitBeforeSoapReply();
  testPlaylistFetchPrecedence();
  testSoapRendererCapabilities();
  testPhoneTrackEnd(false);
  testPhoneTrackEnd(true);
  testLateNextDoesNotOverrideUserPauseOrStop();
  testRadioOwnsTransportUntilFreshPhoneUri();
  testRadioRecoversFromDecoderStall(true);
  testRadioRecoversFromDecoderStall(false);
  for (bool wifi : {false, true}) {
    testRadioDrain(wifi, true);
    testRadioDrain(wifi, false);
  }
  testRadioBackoff(false);
  testRadioBackoff(true);
  testCancelRadioRecovery();
  for (const auto outcome : {CastWaitOutcome::StartRadio, CastWaitOutcome::NextTrack,
                             CastWaitOutcome::Stop, CastWaitOutcome::Pause}) {
    testConfiguredCastWait(outcome);
  }
  testRadioReturnEligibility();
  testRadioReturnCancellation();
  testRadioReturnAfterPhoneHandover();
  testRestoreSomaFmStation();
  testLiveRadioCastDetection();
  testLiveDetectionPreservesPreloadedTrack();
  testReconnect(false);
  testReconnect(true);
  for (const auto previous : {InterruptedPlayback::RecentFailure, InterruptedPlayback::OldFailure,
                              InterruptedPlayback::Completed, InterruptedPlayback::Stopped}) {
    testSourceBeforeOffline(previous);
  }
  std::puts("PASS: SSDP discovery/rebind, independent GENA subscriptions, cast navigation, device-owned playlists, handover, cast wait, and radio/phone ownership");
}
