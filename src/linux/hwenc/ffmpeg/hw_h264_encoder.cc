#include "src/linux/hwenc/ffmpeg/hw_h264_encoder.h"

#include <fcntl.h>
#include "src/linux/hwenc/ffmpeg/ratenregeln.h"
#include "src/linux/hwenc/ffmpeg/hw_nullkopie.h"
#include "src/linux/hwenc/ffmpeg/va_treiber.h"
#include "src/linux/hwenc/hw_gemeinsam.h"
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <mutex>
#include <thread>
#include <vector>
#include <cstring>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <sys/stat.h>

#include "api/video/i420_buffer.h"
#include "api/video_codecs/h264_profile_level_id.h"

#include <dlfcn.h>
#include <va/va.h>
#include "libavutil/hwcontext_vaapi.h"
#include "media/base/media_constants.h"
#include "modules/video_coding/codecs/h264/include/h264_globals.h"
#include "modules/video_coding/include/video_codec_interface.h"
#include "modules/video_coding/include/video_error_codes.h"
#include "rtc_base/logging.h"
#include "rtc_base/time_utils.h"

namespace libwebrtc {

namespace {

bool NvidiaKnotenDa() {
  // ★ Erst nachsehen, ob ueberhaupt eine NVIDIA-Karte da ist. `h264_nvenc`
  // existiert in jedem FFmpeg-Bau, auch auf Rechnern ohne NVIDIA — ein blinder
  // Oeffnungsversuch kostet dort nur Zeit und schreibt Fehler ins Protokoll.
  for (const char* pfad : {"/dev/nvidiactl", "/dev/nvidia0"}) {
    if (::access(pfad, F_OK) == 0) return true;
  }
  return false;
}

// ★ WebRTC liefert I420, die Hardware will NV12. Die Wandlung kostet einen
// Durchlauf über das Bild — sie ist der Preis dafür, dass dieser Encoder mit
// JEDEM Aufnehmer zusammenarbeitet (Kamera, PipeWire, Testbild). Ein echter
// Null-Kopie-Weg ginge nur über DMA-BUF vom Aufnehmer bis in den Encoder, und
// das ist eine eigene Runde.
void I420NachNv12(const webrtc::I420BufferInterface& src, AVFrame* dst) {
  const int w = src.width(), h = src.height();
  for (int y = 0; y < h; ++y) {
    memcpy(dst->data[0] + y * dst->linesize[0], src.DataY() + y * src.StrideY(), w);
  }
  const int cw = (w + 1) / 2, ch = (h + 1) / 2;
  for (int y = 0; y < ch; ++y) {
    uint8_t* zeile = dst->data[1] + y * dst->linesize[1];
    const uint8_t* u = src.DataU() + y * src.StrideU();
    const uint8_t* v = src.DataV() + y * src.StrideV();
    for (int x = 0; x < cw; ++x) {
      zeile[2 * x] = u[x];
      zeile[2 * x + 1] = v[x];
    }
  }
}

// Das im SDP ausgehandelte Profil in FFmpegs Zahl übersetzen.
//
// ★ NICHT EINFACH „constrained baseline" NEHMEN. Der Empfänger hat sich auf
// ein bestimmtes profile-level-id eingelassen; wer etwas anderes sendet,
// riskiert einen Decoder, der aussteigt oder Artefakte zeigt. Was hier
// herauskommt, ist genau das Format, das die Gegenstelle bestellt hat.
int ProfilAus(const webrtc::SdpVideoFormat& format) {
  const auto pl = webrtc::ParseSdpForH264ProfileLevelId(format.parameters);
  if (!pl) return AV_PROFILE_H264_CONSTRAINED_BASELINE;
  switch (pl->profile) {
    case webrtc::H264Profile::kProfileConstrainedBaseline:
      return AV_PROFILE_H264_CONSTRAINED_BASELINE;
    case webrtc::H264Profile::kProfileBaseline:
      return AV_PROFILE_H264_BASELINE;
    case webrtc::H264Profile::kProfileMain:
      return AV_PROFILE_H264_MAIN;
    case webrtc::H264Profile::kProfileConstrainedHigh:
    case webrtc::H264Profile::kProfileHigh:
    case webrtc::H264Profile::kProfilePredictiveHigh444:
      return AV_PROFILE_H264_HIGH;
  }
  return AV_PROFILE_H264_CONSTRAINED_BASELINE;
}

}  // namespace

// ── Verfügbar? ──────────────────────────────────────────────────────────────
namespace {

// ★ hwenc.21 (05.12.2026): Notschalter für den Encoder, im Feld und für
// Prüfläufe. Leer = automatisch; „0“/„aus“ = Software; „vaapi“ bzw. „nvenc“ =
// nur dieser Weg (scheitert er, Software).
std::string HwencSchalter() {
  const char* e = std::getenv("HONEYCORD_HWENC");
  return e ? std::string(e) : std::string();
}

// Erste Zeile von /proc/driver/nvidia/version (proprietärer Treiber), sonst „?“.
std::string NvidiaTreiberFassung() {
  std::FILE* f = std::fopen("/proc/driver/nvidia/version", "r");
  if (!f) return "? (kein /proc/driver/nvidia/version)";
  char z[256] = {0};
  const bool ok = std::fgets(z, sizeof z, f) != nullptr;
  std::fclose(f);
  if (!ok) return "?";
  size_t n = std::strlen(z);
  while (n > 0 && (z[n - 1] == '\n' || z[n - 1] == '\r')) z[--n] = 0;
  return z;
}

// ★★ hwenc.21: NVENC WIRKLICH öffnen, nicht nur das CUDA-Gerät. Bis hwenc.20
// galt „CUDA-Gerät geht“ als „NVENC geht“ — eine Karte ohne Encoder
// (GeForce MX, GT 1030), erschöpfte Sitzungen oder eine fehlende
// libnvidia-encode.so.1 hätten NVENC gewählt und dann JEDES Öffnen in Software
// fallen lassen, ohne die Intel-/AMD-Karte daneben je zu versuchen. Dieselben
// Optionen wie in CodecOeffnen; 256×256, kein Bild, sofort wieder zu.
bool NvencOeffnenGeht(std::string* grund) {
  const auto& api = ffmpeg::Zugriff();
  const AVCodec* codec = api.avcodec_find_encoder_by_name("h264_nvenc");
  if (!codec) { *grund = "FFmpeg ohne h264_nvenc"; return false; }
  AVCodecContext* ctx = api.avcodec_alloc_context3(codec);
  if (!ctx) { *grund = "kein Speicher"; return false; }
  ctx->width = 256;
  ctx->height = 256;
  ctx->pix_fmt = AV_PIX_FMT_NV12;
  ctx->time_base = AVRational{1, 30};
  ctx->framerate = AVRational{30, 1};
  ctx->bit_rate = 1000000;
  ctx->gop_size = 1 << 20;
  ctx->max_b_frames = 0;
  api.av_opt_set(ctx->priv_data, "preset", "p1", 0);
  api.av_opt_set(ctx->priv_data, "tune", "ull", 0);
  api.av_opt_set(ctx->priv_data, "rc", "cbr", 0);
  api.av_opt_set_int(ctx->priv_data, "delay", 0, 0);
  api.av_opt_set_int(ctx->priv_data, "rc-lookahead", 0, 0);
  api.av_opt_set_int(ctx->priv_data, "zerolatency", 1, 0);
  api.av_opt_set_int(ctx->priv_data, "forced-idr", 1, 0);
  api.av_opt_set(ctx->priv_data, "profile", "main", 0);
  const int r = api.avcodec_open2(ctx, codec, nullptr);
  api.avcodec_free_context(&ctx);
  if (r < 0) { *grund = ffmpeg::FehlerText(r); return false; }
  return true;
}

// ★★ hwenc.21: Kann der VA-Treiber H.264 KODIEREN? Nur eine Abfrage der
// Fähigkeiten (vaQueryConfigEntrypoints) — es entsteht kein Encoder und kein
// Kontext, also kein neues Risiko für VCN (hwenc.19). Bis hwenc.20 zählte nur,
// ob das Gerät aufging: nouveau (Mesa) und nvidia-vaapi-driver öffnen ein
// VA-Gerät, kodieren können beide nicht → „VA-API“ gewählt, jedes Öffnen
// gescheitert, Software. Unbekannt (Funktion fehlt, Abfrage scheitert) = wie
// bisher „ja“.
bool VaKannKodieren(AVBufferRef* geraet, std::string* befund) {
  void* va = ::dlopen("libva.so.2", RTLD_NOW | RTLD_NOLOAD);
  if (!va) { *befund = "libva nicht geladen — angenommen"; return true; }
  using MaxFn = int (*)(VADisplay);
  using AbfrageFn = VAStatus (*)(VADisplay, VAProfile, VAEntrypoint*, int*);
  auto max_fn = reinterpret_cast<MaxFn>(::dlsym(va, "vaMaxNumEntrypoints"));
  auto abfrage = reinterpret_cast<AbfrageFn>(::dlsym(va, "vaQueryConfigEntrypoints"));
  ::dlclose(va);  // nur der Referenzzähler; libavutil hält sie weiter
  if (!max_fn || !abfrage) { *befund = "Abfrage nicht verfügbar — angenommen"; return true; }
  auto* hw = reinterpret_cast<AVHWDeviceContext*>(geraet->data);
  VADisplay dpy = reinterpret_cast<AVVAAPIDeviceContext*>(hw->hwctx)->display;
  const int max = max_fn(dpy);
  if (max <= 0 || max > 64) { *befund = "Abfrage ohne Ergebnis — angenommen"; return true; }
  std::vector<VAEntrypoint> punkte(static_cast<size_t>(max));
  bool irgendwas = false;
  for (VAProfile profil : {VAProfileH264ConstrainedBaseline, VAProfileH264Main, VAProfileH264High}) {
    int n = 0;
    if (abfrage(dpy, profil, punkte.data(), &n) != VA_STATUS_SUCCESS) continue;
    irgendwas = true;
    for (int i = 0; i < n && i < max; ++i) {
      if (punkte[i] == VAEntrypointEncSlice || punkte[i] == VAEntrypointEncSliceLP) {
        *befund = "H.264-Encoder vorhanden";
        return true;
      }
    }
  }
  *befund = irgendwas ? "H.264 nur zum Dekodieren" : "kein H.264";
  return false;
}

// Probiert EINEN Weg wirklich aus: Encoder vorhanden und Gerät zu öffnen.
//
// ★ Keine Vermutung, sondern eine Probe. Ein System kann /dev/dri haben und
// trotzdem keinen brauchbaren Treiber; `h264_nvenc` liegt in jedem FFmpeg,
// auch ohne NVIDIA-Karte. Was hier nicht aufgeht, fällt sofort auf Software
// zurück — statt mitten im ersten Gespräch. Seit hwenc.21 steht jeder Schritt
// mit Grund im hwenc.log (vorher nur im WebRTC-Protokoll, das in keinem
// Diagnose-Bündel ankommt).
bool WegGeht(const char* encoder, enum AVHWDeviceType typ, const char* name) {
  const auto& api = ffmpeg::Zugriff();
  if (!api.avcodec_find_encoder_by_name(encoder)) {
    RTC_LOG(LS_INFO) << "[hwenc] FFmpeg ohne " << encoder;
    Protokoll("Encoder-Wahl: FFmpeg ohne %s", encoder);
    return false;
  }
  AVBufferRef* geraet = nullptr;
  const int r = typ == AV_HWDEVICE_TYPE_VAAPI
                    ? vatreiber::GeraetErzeugen(&geraet, "Encoder-Probe")
                    : api.av_hwdevice_ctx_create(&geraet, typ, nullptr, nullptr, 0);
  if (r < 0 || !geraet) {
    RTC_LOG(LS_INFO) << "[hwenc] " << name << "-Gerät nicht zu öffnen ("
                     << ffmpeg::FehlerText(r) << ")";
    Protokoll("Encoder-Wahl: %s-Gerät nicht zu öffnen (%s)", name, ffmpeg::FehlerText(r).c_str());
    return false;
  }
  if (typ == AV_HWDEVICE_TYPE_VAAPI) {
    std::string befund;
    const bool kann = VaKannKodieren(geraet, &befund);
    Protokoll("Encoder-Wahl: VA-Treiber %s — %s", VaTreiber(geraet).c_str(), befund.c_str());
    if (!kann) {
      api.av_buffer_unref(&geraet);
      return false;
    }
  }
  // hwenc.19: Das VA-API-Gerät der Probe bleibt als Dauergerät des Prozesses
  // (s. `VaDauerGeraetSetzen`) — die Probe läuft beim Start, bevor Oberfläche
  // und Medien die Grafikkarte nutzen.
  if (typ == AV_HWDEVICE_TYPE_VAAPI) {
    VaDauerGeraetSetzen(geraet);
  } else {
    api.av_buffer_unref(&geraet);
  }
  return true;
}

// Einmal ermittelt, dann gemerkt: -1 = keiner, sonst der Backend-Wert.
int WegErmitteln() {
  if (!ffmpeg::Laden()) {
    Protokoll("Encoder-Wahl: FFmpeg nicht geladen — Software");
    return -1;
  }
  const std::string schalter = HwencSchalter();
  if (schalter == "0" || schalter == "aus") {
    Protokoll("Encoder-Wahl: HONEYCORD_HWENC=%s — Software", schalter.c_str());
    return -1;
  }
  const bool nur_va = schalter == "vaapi";
  const bool nur_nv = schalter == "nvenc";
  if (!schalter.empty() && !nur_va && !nur_nv)
    Protokoll("Encoder-Wahl: HONEYCORD_HWENC=%s unbekannt — automatisch", schalter.c_str());
  else if (nur_va || nur_nv)
    Protokoll("Encoder-Wahl: HONEYCORD_HWENC=%s", schalter.c_str());
  // ★ NVIDIA zuerst: Steckt eine NVIDIA-Karte im Rechner, ist sie fast immer
  // die kräftigere, und ihr VA-API-Treiber kann ohnehin nur dekodieren.
  if (!nur_va) {
    if (NvidiaKnotenDa()) {
      Protokoll("Encoder-Wahl: NVIDIA-Knoten da, Treiber: %s", NvidiaTreiberFassung().c_str());
      std::string grund;
      if (!WegGeht("h264_nvenc", AV_HWDEVICE_TYPE_CUDA, "CUDA")) {
        Protokoll("Encoder-Wahl: NVENC nicht möglich (CUDA) — weiter%s",
                  nur_nv ? " nicht (nur nvenc)" : " mit VA-API");
      } else if (!NvencOeffnenGeht(&grund)) {
        Protokoll("Encoder-Wahl: NVENC-Probe gescheitert (%s) — weiter%s", grund.c_str(),
                  nur_nv ? " nicht (nur nvenc)" : " mit VA-API");
      } else {
        RTC_LOG(LS_INFO) << "[hwenc] NVENC verfügbar (" << ffmpeg::GeladeneBibliothek() << ")";
        Protokoll("Encoder-Wahl: NVENC (Probe geöffnet, %s)", ffmpeg::GeladeneBibliothek().c_str());
        return static_cast<int>(HwH264Encoder::Backend::kNvenc);
      }
    } else if (nur_nv) {
      Protokoll("Encoder-Wahl: HONEYCORD_HWENC=nvenc, aber kein /dev/nvidia*");
    }
  }
  if (!nur_nv && RenderKnotenDa() && WegGeht("h264_vaapi", AV_HWDEVICE_TYPE_VAAPI, "VA-API")) {
    RTC_LOG(LS_INFO) << "[hwenc] VA-API verfügbar (" << ffmpeg::GeladeneBibliothek() << ")";
    Protokoll("Encoder-Wahl: VA-API (%s)", ffmpeg::GeladeneBibliothek().c_str());
    return static_cast<int>(HwH264Encoder::Backend::kVaapi);
  }
  RTC_LOG(LS_INFO) << "[hwenc] kein Hardware-Encoder — Software";
  Protokoll("Encoder-Wahl: kein Hardware-Encoder — Software (Grafik: %s)",
            GpuBeschreibung().c_str());
  return -1;
}

int GemerkterWeg() {
  static const int weg = WegErmitteln();
  return weg;
}

}  // namespace

// ── Verzögerte Freigabe (hwenc.19, 23.11.2026) ──────────────────────────────
//
// ★★ GEMESSEN auf dem UM890 (Radeon 780M/VCN4, Mesa 26.2.7 im Flatpak und
// 26.3.1, Prüfprogramm test/neuaufsetzen_test.cc): Mesa schickt beim Abbau
// eines VA-Encoders den Sitzungsabschluss nur ASYNCHRON an VCN
// (radeon_enc_destroy: flush(PIPE_FLUSH_ASYNC)) und gibt Puffer samt
// GPU-Adressbereich sofort frei (amdgpu_bo_destroy: UNMAP + va_range_free).
// Werden in diesem Moment Oberflächen abgebaut und neue angelegt und per CPU
// mit Bilddaten gefüllt — Größenwechsel, neues VA-Gerät, oder ein zweiter
// VA-Nutzer im selben Prozess —, kommt bei belegtem VCN (fremder
// HEVC-Encode wie Sunshine) ein Ring-Timeout bzw. Seitenfehler an
// Adressen, die wie Bilddaten aussehen; Mesa bricht ab („context is
// lost"), der fremde VCN-Nutzer stürzt mit.
//
// Deshalb wird ein Bildvorrat oder VA-Gerät, das ein Encoder abgibt, nicht
// sofort freigegeben, sondern frühestens nach `kSpaeterMs` — beim nächsten
// Öffnen oder Kodieren irgendeines Encoders. Kein eigener Faden: Am
// Prozessende bleibt Übriges einfach liegen (kein Treiberaufruf beim
// Beenden). Kommt kein Encoder mehr, bleiben höchstens ein Vorrat und ein
// Gerät belegt, bis zum nächsten Kamera- oder Bildschirmstart.
namespace {
constexpr int64_t kSpaeterMs = 1000;
struct Spaeter {
  AVBufferRef* ref;
  int64_t ab_ms;
};
std::mutex g_spaeter_sperre;
std::vector<Spaeter>* g_spaeter = new std::vector<Spaeter>();  // nie zerstört
// Prüfbefund N4: Kommt nach dem letzten Abgeben kein Encoder mehr (Gespräch
// vorbei), räumt ein kurzlebiger Zeitgeber-Faden die fälligen Reste weg und
// endet, sobald nichts mehr wartet. Am Prozessende gibt er nichts mehr frei
// (`g_prozess_endet`, gesetzt aus atexit unter der Umbau-Sperre) — kein
// Treiberaufruf, während Bibliotheken abgebaut werden.
bool g_zeitgeber_laeuft = false;   // unter g_spaeter_sperre
bool g_prozess_endet = false;      // unter VaUmbauSperre()

void SpaeterAufraeumen(bool vom_zeitgeber = false);

void ZeitgeberStarten() {
  static std::once_flag einmal;
  std::call_once(einmal, [] {
    std::atexit([] {
      std::lock_guard<std::recursive_mutex> umbau(VaUmbauSperre());
      g_prozess_endet = true;
    });
  });
  {
    std::lock_guard<std::mutex> halt(g_spaeter_sperre);
    if (g_zeitgeber_laeuft) return;
    g_zeitgeber_laeuft = true;
  }
  std::thread([] {
    while (true) {
      std::this_thread::sleep_for(std::chrono::milliseconds(kSpaeterMs + 100));
      SpaeterAufraeumen(true);
      std::lock_guard<std::mutex> halt(g_spaeter_sperre);
      if (g_spaeter->empty()) {
        g_zeitgeber_laeuft = false;
        return;
      }
    }
  }).detach();
}

void SpaeterFreigeben(AVBufferRef** ref) {
  if (!ref || !*ref) return;
  {
    std::lock_guard<std::mutex> halt(g_spaeter_sperre);
    g_spaeter->push_back({*ref, webrtc::TimeMillis() + kSpaeterMs});
    *ref = nullptr;
  }
  ZeitgeberStarten();
}

// Fällige Freigaben ausführen. Prüfbefund M5: das Freigeben (vaDestroy… /
// vaTerminate) ist ein Abbau wie jeder andere — unter der Umbau-Sperre und
// danach vermerkt, damit ein gleichzeitiges Anlegen die Ruhezeit abwartet.
void SpaeterAufraeumen(bool vom_zeitgeber) {
  std::vector<AVBufferRef*> faellig;
  {
    std::lock_guard<std::mutex> halt(g_spaeter_sperre);
    if (g_spaeter->empty()) return;
    const int64_t jetzt = webrtc::TimeMillis();
    for (auto it = g_spaeter->begin(); it != g_spaeter->end();) {
      if (it->ab_ms <= jetzt) {
        faellig.push_back(it->ref);
        it = g_spaeter->erase(it);
      } else {
        ++it;
      }
    }
  }
  if (faellig.empty()) return;
  const auto& api = ffmpeg::Zugriff();
  std::lock_guard<std::recursive_mutex> umbau(VaUmbauSperre());
  if (g_prozess_endet) return;   // am Prozessende liegen lassen
  for (AVBufferRef* r : faellig) api.av_buffer_unref(&r);
  VaAbbauVermerken();
  if (vom_zeitgeber)
    Protokoll("Zeitgeber: %zu abgegebene(s) Gerät/Bildvorrat freigegeben (kein Encoder mehr)",
              faellig.size());
}
}  // namespace

// ── Übergang: Kamera auf AMD in Software (hwenc.19, Tims Entscheid 24.11.2026) ──
//
// ★★ GEMESSEN (UM890, Radeon 780M/VCN4, V3 Linux mit echter BRIO, HEVC-Encode
// eines fremden Prozesses daneben — wie Sunshine): Das Öffnen einer neuen
// VA-API-Encoder-Sitzung für die KAMERA bringt VCN in rund einem Viertel bis
// der Hälfte der Läufe zum Hängen (Ring-Timeout, Mesa bricht ab, der fremde
// VCN-Nutzer stürzt mit) — mit Mesa 26.2.7 wie 26.3.1, mit und ohne die
// übrigen hwenc.19-Absicherungen. Die Ursache steht inzwischen fest (Mesa
// löscht den VCN-Sitzungsspeicher nicht, s. ffmpeg_lader.cc) und wird mit dem
// mitgelieferten VA-Treiber behoben; die Kamera kodiert auf VA-API. Der
// Software-Weg (OpenH264 über den Rückfall des SimulcastEncoderAdapter, der
// Bildschirm bleibt VA-API) bleibt nur als Notschalter: HC_KAMERA_SW=1.
namespace {
bool KameraInSoftware() {
  static const bool sw = [] {
    // ★ Vorgabe: Kamera auf VA-API. Der Software-Übergang bleibt nur
    // als Notschalter: HC_KAMERA_SW=1.
    const char* e = std::getenv("HC_KAMERA_SW");
    if (!(e && std::strcmp(e, "1") == 0)) {
      Protokoll("Kamera: VA-API");
      return false;
    }
    // Hersteller: zuerst der VA-Treiber des Prozessgeräts, sonst der Render-Knoten.
    std::string treiber = "?";
    if (AVBufferRef* g = VaDauerGeraetRef()) {
      treiber = VaTreiber(g);
      ffmpeg::Zugriff().av_buffer_unref(&g);
    }
    const std::string va_knoten = vatreiber::VaKnoten();
    const std::string knoten =
        va_knoten.empty() ? "?" : SysfsZeile("/sys/class/drm/" + va_knoten + "/device/vendor");
    const bool amd = treiber.find("AMD") != std::string::npos ||
                     treiber.find("radeonsi") != std::string::npos ||
                     (treiber == "?" && knoten == "0x1002");
    Protokoll("Kamera: %s (VA-Treiber %s, %s %s)",
              amd ? "Software (HC_KAMERA_SW=1, AMD-Übergang)" : "VA-API (HC_KAMERA_SW nur auf AMD)",
              treiber.c_str(), va_knoten.empty() ? "kein Knoten" : va_knoten.c_str(), knoten.c_str());
    return amd;
  }();
  return sw;
}
}  // namespace

bool HwH264Encoder::IstVerfuegbar() { return GemerkterWeg() >= 0; }

HwH264Encoder::Backend HwH264Encoder::GewaehlterWeg() {
  return static_cast<Backend>(GemerkterWeg() < 0 ? 0 : GemerkterWeg());
}

std::string HwH264Encoder::BackendName() {
  if (!IstVerfuegbar()) return std::string();
  const char* n = GewaehlterWeg() == Backend::kNvenc ? "NVENC" : "VA-API";
  return std::string(n) + " (" + ffmpeg::GeladeneBibliothek() + ")";
}

// ── Leben und Sterben ───────────────────────────────────────────────────────
HwH264Encoder::HwH264Encoder(const webrtc::SdpVideoFormat& format)
    // 0,5 … 0,95: derselbe Rahmen wie im AMF-Encoder unter Windows. Hardware
    // trifft die Zielrate selten genau; der Ausgleicher zieht nach, was
    // wirklich herauskommt.
    : bitrate_adjuster_(0.5, 0.95), profil_(ProfilAus(format)) {
  if (IstVerfuegbar()) weg_ = GewaehlterWeg();
  const auto it = format.parameters.find(webrtc::kH264FmtpPacketizationMode);
  if (it != format.parameters.end() && it->second == "0") {
    packetization_mode_ = webrtc::H264PacketizationMode::SingleNalUnit;
  }
}

HwH264Encoder::~HwH264Encoder() {
  std::lock_guard<std::mutex> sperre(mutex_);
  CodecSchliessen();
}

int HwH264Encoder::InitEncode(
    const webrtc::VideoCodec* codec_settings,
    const webrtc::VideoEncoder::Settings& /*settings*/) {
  if (!codec_settings || codec_settings->codecType != webrtc::kVideoCodecH264) {
    return WEBRTC_VIDEO_CODEC_ERR_PARAMETER;
  }
  if (codec_settings->width < 1 || codec_settings->height < 1) {
    return WEBRTC_VIDEO_CODEC_ERR_PARAMETER;
  }
  if (!IstVerfuegbar()) return WEBRTC_VIDEO_CODEC_ERROR;
  std::lock_guard<std::mutex> sperre(mutex_);
  width_ = codec_settings->width;
  height_ = codec_settings->height;
  soll_breite_ = width_;
  soll_hoehe_ = height_;
  framerate_ = codec_settings->maxFramerate ? codec_settings->maxFramerate : 30;
  max_fps_ = framerate_;
  bildrate_richtung_ = 0;
  bildrate_seit_ms_ = 0;
  hoch_seit_ms_ = 0;
  haengt_seit_ms_ = 0;
  runter_ms_ = 0;
  aufsetzen_ausstehend_ = false;
  target_bitrate_bps_ = codec_settings->startBitrate * 1000;
  max_bitrate_bps_ = codec_settings->maxBitrate * 1000;
  if (target_bitrate_bps_ == 0) target_bitrate_bps_ = 1000000;
  // ★★ O34 (2): VA-API nicht mit WebRTCs 290 kbit/s öffnen, sondern ab 720p
  // mit 1300 (darunter anteilig) — die ersten Sekunden waren matschig, und
  // die Schätzung wächst nur, wenn auch gesendet wird. `gefordert_offen_`
  // nimmt darunter denselben Wert: Die 1,1×/1,5×-Schwellen messen damit an
  // der Rate, mit der der Encoder WIRKLICH geöffnet wurde — sonst wäre jede
  // Forderung über 435 ein „Sprung" auf eine Rate, die schon anliegt
  // (Vollbild für nichts). NVENC unverändert.
  if (weg_ != Backend::kNvenc) {
    target_bitrate_bps_ = ratenregeln::Startrate(target_bitrate_bps_, max_bitrate_bps_,
                                                 width_, height_);
  }
  gefordert_offen_ = target_bitrate_bps_;
  forderung_roh_ = target_bitrate_bps_;
  fz_zuletzt_ = std::clamp<uint32_t>(framerate_, std::min<uint32_t>(20, max_fps_),
                                     std::max<uint32_t>(max_fps_, 20));
  if (max_bitrate_bps_ < target_bitrate_bps_) {
    max_bitrate_bps_ = target_bitrate_bps_ * 2;
  }
  bildschirm_ = codec_settings->mode == webrtc::VideoCodecMode::kScreensharing;
  bitrate_adjuster_.SetTargetBitrateBps(target_bitrate_bps_);
  frame_index_ = 0;
  // ★ 17.10.2026: Anlaufphase (s. SetRates); O34: Rampe (s. `LageAuswerten` 1).
  anlauf_bis_ms_ = webrtc::TimeMillis() + kAnlaufMs;
  rampe_bis_ms_ = webrtc::TimeMillis() + ratenregeln::kRampeMs;

  // hwenc.19-Übergang (AMD): Ob Kamera oder Bildschirm, zeigt erst das erste
  // Bild (der Inhaltsmodus sagt es nicht, s. `nullkopie::kBildschirmBildId`).
  // Geöffnet wird trotzdem JETZT, wie bisher — gemessen 24.11.: Öffnen erst
  // beim ersten Bild machte neue VA-Sitzungen im Prüfprogramm anfälliger
  // (Release/Instanz 4/4 und 1/1 Hänger statt 1/3 bzw. 0/1). Für die Kamera
  // ist das Öffnen ohne Bild harmlos: Mesa legt Sitzungsspeicher und
  // VCN-Initialisierung erst beim ersten kodierten Bild an (radeon_vcn_enc.c
  // begin_frame), und der Abbau ohne Sitzung schickt VCN nichts.
  quelle_offen_ = weg_ == Backend::kVaapi && KameraInSoftware();
  return CodecOeffnen();
}

int32_t HwH264Encoder::CodecOeffnen() {
  const auto& api = ffmpeg::Zugriff();
  SpaeterAufraeumen();
  // hwenc.19: prozessweit nur ein Umbau zur Zeit (s. `VaUmbauSperre`).
  std::lock_guard<std::recursive_mutex> umbau(VaUmbauSperre());
  int gewartet_ms = 0;
  // hwenc.19: Reihenfolge beim Neuaufsetzen —
  //   1. alten Encoder leeren (er lebt noch),
  //   2. VA-Gerät und Bildvorrat bereitstellen: behalten, oder NEU ANLEGEN,
  //      SOLANGE DER ALTE ENCODER NOCH LEBT (neue Oberflächen können so nicht
  //      auf eben freigegebenem Speicher des alten Encoders landen),
  //   3. alten Encoder schließen (nur Kontext, Bilder, Paket),
  //   4. Abgelöstes (alter Vorrat, altes Gerät) verzögert freigeben.
  // Jeder Fehlschlag unten ruft `CodecSchliessen()` = alles (verzögert).
  if (ctx_) EncoderLeeren();
  geraet_neu_ = false;
  geraet_uebernommen_ = false;
  vorrat_neu_ = false;

  const bool nvenc = weg_ == Backend::kNvenc;
  const AVCodec* codec =
      api.avcodec_find_encoder_by_name(nvenc ? "h264_nvenc" : "h264_vaapi");
  if (!codec) {
    CodecSchliessen();   // der alte ist schon geleert — nicht offen lassen
    return WEBRTC_VIDEO_CODEC_ERROR;
  }

  int r = 0;
  if (!nvenc) {
    // ★ NUR VA-API braucht diesen Vorbau. NVENC nimmt Bilder aus dem
    // Arbeitsspeicher entgegen und lädt sie selbst hoch — ein eigener
    // Bildspeicher waere dort nur Ballast.
    // ★ Null-Kopie (08.11.2026): dasselbe VA-Gerät wie der Wandler am
    // Bildschirm-Aufnehmer — nur dann darf eine Oberfläche von dort ohne
    // Umweg hier hinein. Ist die Null-Kopie aus, wie bisher ein eigenes.
    // hwenc.19: Ein behaltenes eigenes Gerät weicht dem gemeinsamen, sobald
    // die Null-Kopie steht (wie bisher beim nächsten Öffnen) — sonst nähme
    // der Encoder GPU-Bilder des Aufnehmers nicht mehr direkt.
    if (hw_device_ && nullkopie::Aktiv() && !nullkopie::GeraetIstGemeinsam(hw_device_)) {
      SpaeterFreigeben(&hw_frames_);
      SpaeterFreigeben(&hw_device_);
    }
    if (!hw_device_) {
      geraet_uebernommen_ = true;
      hw_device_ = nullkopie::GeraetRef();
      // hwenc.19: sonst das Dauergerät des Prozesses — außer es ist auf ihm
      // schon einmal gescheitert (dann ein eigenes, frisches).
      if (!hw_device_ && !dauer_meiden_) hw_device_ = VaDauerGeraetRef();
      if (!hw_device_) {
        geraet_uebernommen_ = false;
        geraet_neu_ = true;
        gewartet_ms += VaRuheAbwarten();
        r = vatreiber::GeraetErzeugen(&hw_device_, "Encoder");
      }
    }
    if (r < 0 || !hw_device_) {
      RTC_LOG(LS_ERROR) << "[hwenc] VA-API-Gerät: " << ffmpeg::FehlerText(r);
      CodecSchliessen();
      return WEBRTC_VIDEO_CODEC_ERROR;
    }
    {
      // Einmal je Prozess fragen und nennen. Statische Initialisierung ist
      // threadsicher — Kamera- und Bildschirm-Encoder öffnen nebeneinander.
      static const std::string treiber = [this] {
        std::string t = VaTreiber(hw_device_);
        Protokoll("VA-Treiber: %s", t.c_str());
        Protokoll("System: %s", SystemLage().c_str());
        return t;
      }();
      // Nur iHD ist gemessen; i965 meldet sich ebenfalls als „Intel".
      intel_ = treiber.find("iHD") != std::string::npos;
    }

    // Bildspeicher der Hardware — der Encoder nimmt nur Bilder an, die aus
    // seinem eigenen Vorrat stammen; deshalb muss der Vorrat vor dem Öffnen
    // stehen.
    // hwenc.19: Ein Vorrat derselben Größe auf demselben Gerät bleibt über
    // das Neuaufsetzen erhalten (keine Oberflächen abbauen und neu anlegen,
    // während VCN den Abbau des alten Encoders noch abarbeiten kann).
    if (hw_frames_) {
      const auto* alt = reinterpret_cast<const AVHWFramesContext*>(hw_frames_->data);
      if (alt->width != width_ || alt->height != height_ || !alt->device_ref ||
          alt->device_ref->data != hw_device_->data) {
        SpaeterFreigeben(&hw_frames_);
      }
    }
    if (!hw_frames_) {
      vorrat_neu_ = true;
      gewartet_ms += VaRuheAbwarten();
      hw_frames_ = api.av_hwframe_ctx_alloc(hw_device_);
      if (!hw_frames_) {
        CodecSchliessen();
        return WEBRTC_VIDEO_CODEC_MEMORY;
      }
      auto* rahmen = reinterpret_cast<AVHWFramesContext*>(hw_frames_->data);
      rahmen->format = AV_PIX_FMT_VAAPI;
      rahmen->sw_format = AV_PIX_FMT_NV12;
      rahmen->width = width_;
      rahmen->height = height_;
      // 8 Bilder: genug, dass Hochladen und Kodieren einander nicht ausbremsen,
      // klein genug, dass bei großen Auflösungen kein Videospeicher brachliegt.
      rahmen->initial_pool_size = 8;
      r = api.av_hwframe_ctx_init(hw_frames_);
      if (r < 0) {
        RTC_LOG(LS_ERROR) << "[hwenc] Bildspeicher: " << ffmpeg::FehlerText(r);
        CodecSchliessen();
        return WEBRTC_VIDEO_CODEC_ERROR;
      }
    }
  }
  // 3. Erst jetzt den alten Encoder schließen (schon geleert).
  CodecSchliessen(Schliessen::kNurEncoder);
  if (gewartet_ms > 0) {
    Protokoll("Umbau: %d ms gewartet (eben baute ein anderer VA-Nutzer ab)", gewartet_ms);
  }

  ctx_ = api.avcodec_alloc_context3(codec);
  if (!ctx_) {
    CodecSchliessen();
    return WEBRTC_VIDEO_CODEC_MEMORY;
  }
  ctx_->width = width_;
  ctx_->height = height_;
  // NVENC bekommt NV12 direkt; VA-API bekommt Oberflächen mit NV12 darin.
  ctx_->pix_fmt = nvenc ? AV_PIX_FMT_NV12 : AV_PIX_FMT_VAAPI;
  ctx_->sw_pix_fmt = AV_PIX_FMT_NV12;
  // ★ Zeitbasis in Millisekunden. WebRTC rechnet in 90 kHz, FFmpeg braucht nur
  // eine monoton steigende Zahl — den RTP-Stempel setzen wir beim
  // Weiterreichen ohnehin selbst.
  ctx_->time_base = AVRational{1, 1000};
  // ★ 25.09.2026: Bildrate in einen vernünftigen Bereich zwingen — sie kommt
  // seit heute auch aus `SetRates` (gemessene Eingangsrate), und 0 oder
  // Ausreißer würden die Ratensteuerung des Treibers verbiegen.
  // Untergrenze 20: Ein ruhender Bildschirm meldet 1–5 fps; mit 5 geöffnet,
  // liefe bei plötzlicher Bewegung (60 fps) das Zwölffache der Rate heraus.
  // Nur VA-API (NVENC bleibt wie gehabt), und nie über maxFramerate hinaus —
  // eine 15-fps-Kamera bleibt bei 15 (Prüfbefund M3).
  if (!nvenc) {
    framerate_ = std::clamp<uint32_t>(framerate_, std::min<uint32_t>(20, max_fps_),
                                      std::max<uint32_t>(max_fps_, 20));
  }
  ctx_->framerate = AVRational{static_cast<int>(framerate_), 1};
  ctx_->bit_rate = target_bitrate_bps_;
  // ★★ GEMESSEN 21.09.2026 (Tim: „alle 2–5 Sekunden scheint das Bild kurz zu
  // stehen", bei 7,8 Mbit/s Ziel und 60 Bildern/s):
  //
  // Die Spitzenrate hing am DECKEL der Qualitätsstufe (24 Mbit/s), nicht am
  // tatsächlichen Ziel. Der Encoder durfte also jederzeit auf das Dreifache
  // ausbrechen, und der Puffer (halber Deckel = 12 Mbit) reichte für rund
  // ANDERTHALB SEKUNDEN dieser Spitze. Genau das kam in den Zahlen an: 9677
  // kbit/s gemessen, wo 7825 vorgegeben waren. Ein solcher Ausbruch muss über
  // die Leitung geschoben werden, und solange das läuft, wartet der Empfänger
  // — das Bild steht kurz und holt dann auf.
  //
  // Für ein Gespräch ist eine gleichmäßige Rate mehr wert als eine hohe
  // Spitze. Also: Spitzenrate = Ziel (knapp darüber, damit die Steuerung Luft
  // hat), Puffer eine halbe Sekunde AM ZIEL statt am Deckel.
  // ★★ GEMESSEN 21.09.2026, 22:23 (2.6.233 mit „Spitze = Ziel + 10 %"): Der
  // AMD-Treiber lieferte trotzdem das DOPPELTE — 2024 kbit/s vorgegeben,
  // 3300–4200 gesendet; der Ausgleicher halbierte deshalb sein Ziel
  // („fordert 1492 → nach Ausgleich 712"). Im VBR-Modus nimmt radeonsi die
  // Spitzenrate offenbar als Empfehlung. Also ausdrücklich CBR: Spitze =
  // Ziel, Modus benannt, Puffer eine halbe Sekunde, zu drei Vierteln
  // vorgefüllt, damit der Start nicht mit einem Loch beginnt.
  ctx_->rc_max_rate = target_bitrate_bps_;
  ctx_->rc_buffer_size = static_cast<int>(target_bitrate_bps_ / 2);
  ctx_->rc_initial_buffer_occupancy = ctx_->rc_buffer_size * 3 / 4;
  if (!nvenc) {
    api.av_opt_set(ctx_->priv_data, "rc_mode", "CBR", 0);
    // ★ 17.10.2026, gemessen auf einer UHD 630 (iHD 25.2.3, 720p, 1 Mbit/s):
    // Qualitätsstufe 1 statt der Treibervorgabe 4 hebt SSIM 0,939 → 0,942 bei
    // gleichem Tempo. NUR Intel — was radeonsi aus der Stufe macht, ist
    // ungemessen, und dort läuft es gut.
    if (intel_) api.av_opt_set(ctx_->priv_data, "quality", "1", 0);
  }
  // ★ KEINE periodischen Keyframes. WebRTC fordert sie an, wenn ein Empfänger
  // eines braucht; von selbst gesendete kosten nur Bandbreite. `gop_size`
  // lässt sich nicht abschalten, also setzen wir ihn außer Reichweite.
  ctx_->gop_size = 1 << 20;
  // ★ KEINE B-Bilder. Sie brauchen Umordnung und kosten mindestens ein Bild
  // Verzögerung — in einer Konferenz spürbar, und WebRTCs Paketierung erwartet
  // sie ohnehin nicht.
  ctx_->max_b_frames = 0;
  // ★ `refs = 1` NUR fuer VA-API (Pruefbefund 19.09.2026). NVENC liest alles
  // ausser 0 als „mehrere Referenzbilder" und verlangt dafuer eine Faehigkeit,
  // die es erst ab Turing gibt — auf einer GTX 9xx/10xx schlaegt avcodec_open2
  // damit IMMER fehl. Das Protokoll haette „NVENC verfuegbar" gemeldet und der
  // Client dauerhaft in Software kodiert.
  if (!nvenc) ctx_->refs = 1;
  ctx_->profile = profil_;
  if (!nvenc) {
    ctx_->hw_frames_ctx = api.av_buffer_ref(hw_frames_);
    if (!ctx_->hw_frames_ctx) {
      CodecSchliessen();
      return WEBRTC_VIDEO_CODEC_MEMORY;
    }
  }

  if (nvenc) {
    // ★ Private Optionen von h264_nvenc, alle auf Gespräch statt Aufnahme
    // ausgelegt: `p1` ist die schnellste Voreinstellung, `ull` (ultra low
    // latency) verzichtet auf Blick nach vorn, `cbr` hält die Rate, und
    // `delay=0` gibt jedes Bild sofort heraus statt es zu puffern.
    // Vorausschau abschalten ist Pflicht — sie kostet Bilder Verzögerung.
    api.av_opt_set(ctx_->priv_data, "preset", "p1", 0);
    api.av_opt_set(ctx_->priv_data, "tune", "ull", 0);
    api.av_opt_set(ctx_->priv_data, "rc", "cbr", 0);
    api.av_opt_set_int(ctx_->priv_data, "delay", 0, 0);
    api.av_opt_set_int(ctx_->priv_data, "rc-lookahead", 0, 0);
    api.av_opt_set_int(ctx_->priv_data, "zerolatency", 1, 0);
    // ★ OHNE DIES IST EIN ANGEFORDERTES KEYFRAME KEIN IDR (Pruefbefund
    // 19.09.2026): NVENC macht aus `pict_type = I` ohne `forced-idr` nur ein
    // I-Bild ohne Wiedereinstiegspunkt, und `AV_PKT_FLAG_KEY` bleibt aus. Mit
    // unserem sehr grossen gop_size waere nur das allererste Bild ein IDR —
    // jeder spaeter Hinzukommende saehe nie ein Bild. Das ist das Gegenstueck
    // zum `idr_interval=0` auf der VA-API-Seite.
    api.av_opt_set_int(ctx_->priv_data, "forced-idr", 1, 0);
    // ★ `ctx_->profile` ueberschreibt NVENC mit seiner eigenen Option (Vorgabe
    // `main`) — das ausgehandelte SDP-Profil ginge also verloren. NVENC kennt
    // kein Constrained Baseline; `baseline` ist die naechstliegende Abbildung.
    api.av_opt_set(ctx_->priv_data, "profile",
                   profil_ == AV_PROFILE_H264_HIGH   ? "high"
                   : profil_ == AV_PROFILE_H264_MAIN ? "main"
                                                     : "baseline",
                   0);
  } else {
    // ★ Private Optionen von h264_vaapi. `async_depth=1` heißt: ein Bild
    // hinein, ein Bild heraus — mehr Tiefe brächte Durchsatz, den wir nicht
    // brauchen, und Verzögerung, die wir nicht wollen. Die Ratensteuerung
    // lassen wir bewusst auf „auto": nicht jeder Treiber kann CBR, und ein
    // abgelehnter Modus kostet uns den ganzen Hardware-Weg.
    api.av_opt_set(ctx_->priv_data, "async_depth", "1", 0);
    // `idr_interval=0`: jedes angeforderte Keyframe wird ein echtes IDR, damit
    // ein neu hinzugekommener Empfänger wirklich einsteigen kann.
    api.av_opt_set(ctx_->priv_data, "idr_interval", "0", 0);
  }

  r = api.avcodec_open2(ctx_, codec, nullptr);
  if (r < 0) {
    RTC_LOG(LS_ERROR) << "[hwenc] Encoder öffnen: " << ffmpeg::FehlerText(r);
    Protokoll("Encoder öffnen gescheitert: %s %ux%u — %s", nvenc ? "NVENC" : "VA-API", width_,
              height_, ffmpeg::FehlerText(r).c_str());
    CodecSchliessen();
    return WEBRTC_VIDEO_CODEC_ERROR;
  }

  sw_frame_ = api.av_frame_alloc();
  hw_frame_ = api.av_frame_alloc();
  packet_ = api.av_packet_alloc();
  if (!sw_frame_ || !hw_frame_ || !packet_) {
    CodecSchliessen();
    return WEBRTC_VIDEO_CODEC_MEMORY;
  }
  sw_frame_->format = AV_PIX_FMT_NV12;
  sw_frame_->width = width_;
  sw_frame_->height = height_;
  r = api.av_frame_get_buffer(sw_frame_, 32);
  if (r < 0) {
    RTC_LOG(LS_ERROR) << "[hwenc] Zwischenbild: " << ffmpeg::FehlerText(r);
    CodecSchliessen();
    return WEBRTC_VIDEO_CODEC_MEMORY;
  }

  // ★ Frischer Kontext, frische Zählung (Prüfbefund 19.09.2026): Ohne das
  // greift die Regel „das erste Bild ist ein Keyframe" nach einem Neu-Aufsetzen
  // aus `Encode` heraus nicht mehr — und genau dann braucht der Empfänger
  // eines.
  frame_index_ = 0;
  bilder_seit_oeffnen_ = 0;
  versuche_seit_oeffnen_ = 0;
  stempel_.clear();
  oeffnen_scheiterte_ = false;
  misslungene_versuche_ = 0;
  letztes_aufsetzen_ms_ = webrtc::TimeMillis();
  framerate_offen_ = framerate_;
  // hwenc.11: die bisher gezählten Bytes gehören zum alten Ziel.
  AusgabeFensterLeeren();
  {
    static bool gpu_genannt = false;
    if (!gpu_genannt) {
      gpu_genannt = true;
      Protokoll("Grafik: %s", GpuBeschreibung().c_str());
    }
  }

  RTC_LOG(LS_INFO) << "[hwenc] " << (nvenc ? "NVENC" : "VA-API")
                   << " offen: " << width_ << "x" << height_
                   << " @" << framerate_ << ", " << (target_bitrate_bps_ / 1000)
                   << " kbit/s, Profil " << profil_
                   << (bildschirm_ ? ", Bildschirm" : "");
  Protokoll("offen: %s %ux%u @%u  ziel %u kbit/s  spitze %lld  puffer %d kbit  %s  Profil %d%s%s",
            nvenc ? "NVENC" : "VA-API", width_, height_, framerate_,
            target_bitrate_bps_ / 1000,
            static_cast<long long>(ctx_->rc_max_rate / 1000), ctx_->rc_buffer_size / 1000,
            nvenc ? "nvenc-rc" : "CBR", profil_,
            bildschirm_ ? "  Bildschirm" : "",
            nvenc ? ""
            : geraet_neu_         ? "  (eigenes Gerät neu)"
            : geraet_uebernommen_ ? "  (Gerät des Prozesses, Vorrat neu)"
            : vorrat_neu_         ? "  (Gerät behalten, Vorrat neu)"
                                  : "  (Gerät und Vorrat behalten)");
  return WEBRTC_VIDEO_CODEC_OK;
}

void HwH264Encoder::CodecSchliessen(Schliessen art) {
  if (!ffmpeg::Laden()) return;
  const auto& api = ffmpeg::Zugriff();
  // hwenc.19: Abbau unter der prozessweiten Umbau-Sperre und vermerkt
  // (rekursiv — `CodecOeffnen` hält sie schon).
  std::lock_guard<std::recursive_mutex> umbau(VaUmbauSperre());
  // hwenc.19: erst leeren — kein Auftrag des Encoders darf noch offen sein,
  // wenn er (und mit ihm seine Puffer) freigegeben wird.
  if (ctx_) EncoderLeeren();
  if (packet_) api.av_packet_free(&packet_);
  if (sw_frame_) api.av_frame_free(&sw_frame_);
  if (hw_frame_) api.av_frame_free(&hw_frame_);
  // Der Kontext hält eine eigene Referenz auf hw_frames_; free_context gibt
  // sie zurück, unsere eigene lösen wir danach (nur bei `kAlles`).
  if (ctx_) {
    api.avcodec_free_context(&ctx_);
    if (weg_ != Backend::kNvenc) VaAbbauVermerken();
  }
  packet_ = nullptr;
  sw_frame_ = nullptr;
  hw_frame_ = nullptr;
  ctx_ = nullptr;
  if (art == Schliessen::kNurEncoder) return;
  // Verzögert, s. `SpaeterFreigeben` (auch bei Release und Zerstören).
  SpaeterFreigeben(&hw_frames_);
  SpaeterFreigeben(&hw_device_);
}

void HwH264Encoder::EncoderLeeren() {
  const auto& api = ffmpeg::Zugriff();
  // Ohne Paket war das Öffnen nicht bis zum Ende gekommen — nichts zu leeren.
  if (!ctx_ || !packet_) return;
  // ★ Seit dem Öffnen kein Bild hineingegeben → nichts zu leeren. GEMESSEN
  // 24.11.2026: send_frame(NULL) auf einem h264_vaapi-Encoder ohne ein
  // einziges Bild stürzt in FFmpeg 7.1.5 ab (SIGSEGV in libavcodec, Stapel
  // EncoderLeeren → avcodec_send_frame). Kommt vor bei Release/Neuöffnen vor
  // dem ersten Bild und beim Kamera-Übergang (geöffnet, nie kodiert).
  if (bilder_seit_oeffnen_ == 0) return;
  int r = api.avcodec_send_frame(ctx_, nullptr);
  if (r < 0 && r != AVERROR_EOF) {
    Protokoll("Leeren vor dem Schliessen: send_frame(NULL) %s — schliesse trotzdem",
              ffmpeg::FehlerText(r).c_str());
    return;
  }
  // Bei async_depth 1 kommt hier höchstens ein Paket; die Grenze schützt nur
  // vor einem Treiber, der nie EOF meldet.
  int pakete = 0;
  for (int i = 0; i < 64; ++i) {
    r = api.avcodec_receive_packet(ctx_, packet_);
    if (r == AVERROR_EOF) break;
    if (r < 0) {
      Protokoll("Leeren vor dem Schliessen: receive_packet %s — schliesse trotzdem",
                ffmpeg::FehlerText(r).c_str());
      break;
    }
    ++pakete;
    if (im_encode_ && callback_) PaketAbliefern();
    api.av_packet_unref(packet_);
  }
  if (pakete > 0) {
    Protokoll("Leeren vor dem Schliessen: %d Paket(e) %s", pakete,
              im_encode_ && callback_ ? "abgeliefert" : "verworfen");
  }
}

int32_t HwH264Encoder::Release() {
  std::lock_guard<std::mutex> sperre(mutex_);
  CodecSchliessen();
  callback_ = nullptr;
  return WEBRTC_VIDEO_CODEC_OK;
}

int32_t HwH264Encoder::RegisterEncodeCompleteCallback(
    webrtc::EncodedImageCallback* callback) {
  std::lock_guard<std::mutex> sperre(mutex_);
  callback_ = callback;
  return WEBRTC_VIDEO_CODEC_OK;
}

// ── Kodieren ────────────────────────────────────────────────────────────────
int32_t HwH264Encoder::Encode(
    const webrtc::VideoFrame& frame,
    const std::vector<webrtc::VideoFrameType>* frame_types) {
  std::lock_guard<std::mutex> sperre(mutex_);
  if (!callback_) return WEBRTC_VIDEO_CODEC_UNINITIALIZED;
  // hwenc.19: Pakete, die beim Neuaufsetzen aus dem Leeren kommen, gehören
  // zum laufenden Strom und gehen an den Rückruf (s. `EncoderLeeren`).
  struct ImEncode {
    bool& m;
    explicit ImEncode(bool& b) : m(b) { m = true; }
    ~ImEncode() { m = false; }
  } im_encode(im_encode_);
  SpaeterAufraeumen();

  // hwenc.19-Übergang (AMD): beim ersten Bild nach InitEncode entscheiden.
  // Bildschirm (Kennung des Aufnehmers oder sein GPU-Bild) → VA-API wie
  // bisher; alles andere (Kamera) → den noch unbenutzten Encoder schließen
  // (VCN hat von ihm nie einen Auftrag gesehen) und FALLBACK_SOFTWARE: die
  // Hülle des SimulcastEncoderAdapter schaltet mit diesem Bild auf OpenH264.
  if (quelle_offen_) {
    quelle_offen_ = false;
    const bool schirm = frame.id() == nullkopie::kBildschirmBildId ||
                        nullkopie::IstAufnahmeBild(*frame.video_frame_buffer());
    Protokoll("Quelle %dx%d (Bild %dx%d, Kennung %u): %s", width_, height_,
              frame.width(), frame.height(), static_cast<unsigned>(frame.id()),
              schirm ? "Bildschirm → VA-API" : "Kamera → Software (AMD-Übergang)");
    if (!schirm) {
      CodecSchliessen();
      return WEBRTC_VIDEO_CODEC_FALLBACK_SOFTWARE;
    }
  }

  // ★ NICHT ENDGÜLTIG AUFGEBEN (Prüfbefund 19.09.2026). Ein gescheitertes
  // Öffnen kann vorübergehend sein — Gerät belegt, Bildspeicher erschöpft,
  // VA-Kontext nach Suspend verloren. Ohne erneuten Versuch bliebe das Bild
  // für den Rest des Gesprächs schwarz. Also alle 30 Bilder (rund eine
  // Sekunde) ein neuer Anlauf; nach zehn vergeblichen geben wir an WebRTC
  // ab, damit der umhüllende Adapter in Software weitermacht.
  // ★ Null-Kopie (Prüfbefund S1, 08.11.2026): Mit supports_native_handle
  // überspringt WebRTC für GPU-Bilder das Zuschneiden und Verkleinern auf die
  // Encoder-Größe (VideoStreamEncoder, ebenso der SimulcastEncoderAdapter) —
  // die Auflösungsstufe der App (scaleResolutionDownBy, 1080p→720p→540p)
  // ginge verloren und der Encoder setzte sich auf die volle Größe neu auf.
  // Also hier dieselbe Regel wie dort, auf der Grafikkarte.
  webrtc::scoped_refptr<webrtc::VideoFrameBuffer> eingang = frame.video_frame_buffer();
  if (weg_ == Backend::kVaapi && eingang->type() == webrtc::VideoFrameBuffer::Type::kNative &&
      soll_breite_ > 0 && soll_hoehe_ > 0 &&
      (eingang->width() != soll_breite_ || eingang->height() != soll_hoehe_)) {
    const int dw = eingang->width() - soll_breite_, dh = eingang->height() - soll_hoehe_;
    if (dw >= 0 && dh >= 0 && dw < 4 && dh < 4) {
      int ox = (dw + 1) / 2, oy = (dh + 1) / 2;
      ox -= ox % 2;
      oy -= oy % 2;
      eingang = eingang->CropAndScale(ox, oy, soll_breite_, soll_hoehe_, soll_breite_, soll_hoehe_);
    } else {
      eingang = eingang->Scale(soll_breite_, soll_hoehe_);
    }
    if (!eingang) {
      RTC_LOG(LS_ERROR) << "[hwenc] GPU-Bild nicht auf Encoder-Größe zu bringen — verworfen";
      // Ein angefordertes Schlüsselbild darf mit dem Bild nicht verloren gehen.
      if (frame_types) {
        for (const auto& t : *frame_types)
          if (t == webrtc::VideoFrameType::kVideoFrameKey) schluessel_nachholen_ = true;
      }
      return WEBRTC_VIDEO_CODEC_OK;
    }
  }

  if (!ctx_ && oeffnen_scheiterte_) {
    if (misslungene_versuche_ >= 10) {
      Protokoll("Encoder: 10 Öffnungsversuche gescheitert — Software");
      return WEBRTC_VIDEO_CODEC_FALLBACK_SOFTWARE;
    }
    if (++wiederanlauf_zaehler_ % 30 != 0) return WEBRTC_VIDEO_CODEC_ERROR;
    width_ = eingang->width();
    height_ = eingang->height();
    // hwenc.19: nach einem Fehlschlag nicht wieder auf das Dauergerät (es
    // könnte nach einem GPU-Reset unbrauchbar sein), sondern ein frisches.
    dauer_meiden_ = true;
    if (CodecOeffnen() != WEBRTC_VIDEO_CODEC_OK) {
      oeffnen_scheiterte_ = true;
      ++misslungene_versuche_;
      return WEBRTC_VIDEO_CODEC_ERROR;
    }
  }
  if (!ctx_) return WEBRTC_VIDEO_CODEC_UNINITIALIZED;
  const auto& api = ffmpeg::Zugriff();

  // Größenwechsel: neu aufsetzen. Das kommt bei jeder Stufenänderung vor, und
  // der Bildspeicher der Hardware liegt auf eine feste Größe fest.
  if (eingang->width() != width_ || eingang->height() != height_) {
    width_ = eingang->width();
    height_ = eingang->height();
    const int32_t r = CodecOeffnen();
    if (r != WEBRTC_VIDEO_CODEC_OK) {
      oeffnen_scheiterte_ = true;
      ++misslungene_versuche_;
      return r;
    }
  }

  if (weg_ != Backend::kNvenc) {
    const int64_t jetzt = webrtc::TimeMillis();
    // ★★ 23.10.2026 (hwenc.10): die zeitbasierten Folgen auch HIER prüfen.
    // WebRTC ruft `SetRates` nur, wenn sich etwas ändert; bleibt die Forderung
    // stehen, käme die 3-s-Grenze sonst nie zur Auswertung. Pro Bild nur ein
    // paar Ganzzahlvergleiche (s. `LageAuswerten`).
    bool hoch_folge = false;
    bool bildrate = false;
    bool unterschuss = false;   // hwenc.11, behandelt wie `hoch_folge`
    LageAuswerten(jetzt, &hoch_folge, &bildrate, &unterschuss);
    const bool folge_lage = hoch_folge || bildrate || unterschuss;
    bool frisch = false;   // erst in diesem Aufruf gemerkt (fürs Protokoll)
    if (!aufsetzen_ausstehend_ && folge_lage) {
      frisch = true;
      aufsetzen_ausstehend_ = true;
      ausstehend_gefordert_ = forderung_roh_;
      ausstehend_fz_ = fz_zuletzt_;
      ausstehend_hoch_ = hoch_folge;
      ausstehend_runter_ = false;
      ausstehend_bildrate_ = bildrate;
      ausstehend_folge_ = hoch_folge;
      ausstehend_nur_folge_ = true;
      // O34: in der Rampe aufwärts 2 s (dieselbe Sperre wie in `SetRates`).
      ausstehend_sperre_ms_ = (hoch_folge && jetzt < rampe_bis_ms_)   ? ratenregeln::kRampeSperreMs
                              : (bildrate && bildrate_richtung_ > 0) ? 3000
                              : (hoch_folge || unterschuss)          ? 5000
                                                                     : 10000;
    } else if (aufsetzen_ausstehend_ && ausstehend_nur_folge_ && !folge_lage) {
      // Die Folge ist abgerissen: ein nur aus ihr gemerkter Sprung verfällt.
      aufsetzen_ausstehend_ = false;
    } else if (aufsetzen_ausstehend_ && !ausstehend_runter_ && (hoch_folge || unterschuss) &&
               ausstehend_sperre_ms_ > 5000) {
      // Ein gemerkter 1,5×-Sprung (10 s) ist inzwischen auch eine Folge: dann
      // gilt deren kürzere Sperrzeit, auch wenn kein SetRates mehr kommt.
      if (hoch_folge) {
        ausstehend_hoch_ = true;
        ausstehend_folge_ = true;
      }
      ausstehend_sperre_ms_ = 5000;
    }

    // ★★ 09.10.2026: einen in die Sperrzeit gefallenen Ratensprung nachholen
    // (s. `aufsetzen_ausstehend_`). Nur VA-API — NVENC stellt sich in SetRates
    // selbst um und merkt nie etwas vor.
    if (aufsetzen_ausstehend_ && jetzt - letztes_aufsetzen_ms_ >= ausstehend_sperre_ms_) {
      aufsetzen_ausstehend_ = false;
      uint32_t neu = bitrate_adjuster_.GetAdjustedBitrateBps();
      uint32_t gefordert = ausstehend_gefordert_;
      uint32_t gesendet = 0;
      // hwenc.11: Besteht der Unterschuss JETZT (frisch gewertet), gilt sein
      // Ziel — gerechnet mit der aktuellen Forderung, nicht der gemerkten.
      if (unterschuss && !ausstehend_runter_) {
        neu = std::max(neu, UnterschussZiel());
        gefordert = forderung_roh_;
        gesendet = gesendet_bps_;
      }
      VaapiNeuAufsetzen(neu, gefordert, ausstehend_hoch_, ausstehend_runter_,
                        ausstehend_bildrate_, ausstehend_folge_, ausstehend_fz_, jetzt,
                        frisch ? "" : "nachgeholt ", gesendet);
      if (!ctx_) return WEBRTC_VIDEO_CODEC_ERROR;   // Wiederanlauf oben greift
    }
  }

  bool keyframe = false;
  if (frame_types) {
    for (const auto& t : *frame_types) {
      if (t == webrtc::VideoFrameType::kVideoFrameKey) keyframe = true;
    }
  }
  // Das erste Bild nach dem Öffnen ist immer ein Keyframe — sonst hat der
  // Empfänger nichts, worauf er aufsetzen kann.
  if (frame_index_ == 0) keyframe = true;
  if (schluessel_nachholen_) {
    keyframe = true;
    schluessel_nachholen_ = false;
  }

  const int64_t t0 = webrtc::TimeMicros();
  // ★ Null-Kopie (08.11.2026): Ein Bildschirmbild, das schon als NV12 auf
  // der Grafikkarte liegt (gleiches VA-Gerät, gleiche Größe), geht ohne
  // Zurücklesen, Umrechnen und Hochladen hinein.
  const AVFrame* gpu = weg_ == Backend::kVaapi
                           ? nullkopie::AlsVaRahmen(*eingang, hw_device_,
                                                    width_, height_)
                           : nullptr;
  int r = 0;
  int64_t t1 = t0;
  if (!gpu) {
    auto puffer = eingang->ToI420();
    if (!puffer) return WEBRTC_VIDEO_CODEC_ERROR;
    t1 = webrtc::TimeMicros();
    r = api.av_frame_make_writable(sw_frame_);
    if (r < 0) {
      RTC_LOG(LS_ERROR) << "[hwenc] make_writable: " << ffmpeg::FehlerText(r);
      return WEBRTC_VIDEO_CODEC_ERROR;
    }
    I420NachNv12(*puffer, sw_frame_);
  }
  const int64_t t2 = webrtc::TimeMicros();
  const int64_t pts = frame_index_++;
  // Prüfbefund M6: `bilder_seit_oeffnen_` zählt erst NACH einem gelungenen
  // send_frame (unten) — scheitert das erste Bild vorher (Bildpuffer,
  // Hochladen, send_frame), hat der Encoder kein Bild, und das Leeren beim
  // Schließen darf kein send_frame(NULL) schicken (SIGSEGV in FFmpeg 7.1.5).
  ++versuche_seit_oeffnen_;
  sw_frame_->pts = pts;
  sw_frame_->pict_type = keyframe ? AV_PICTURE_TYPE_I : AV_PICTURE_TYPE_NONE;
  if (keyframe) keyframe_angefordert_ = true;

  // Zeitangaben unter der pts merken — siehe `Stempel` im Kopf.
  Stempel st;
  st.rtp = frame.rtp_timestamp();
  st.ntp = frame.ntp_time_ms();
  st.render = frame.render_time_ms();
  st.rotation = frame.rotation();
  stempel_[pts] = st;
  // Die Tabelle darf nicht wachsen, wenn ein Bild einmal nicht zurückkommt.
  while (stempel_.size() > 32) stempel_.erase(stempel_.begin());

  // VA-API will das Bild im Grafikspeicher; NVENC nimmt es aus dem
  // Arbeitsspeicher und lädt selbst hoch.
  AVFrame* hinein = sw_frame_;
  if (gpu) {
    api.av_frame_unref(hw_frame_);
    r = api.av_frame_ref(hw_frame_, gpu);
    if (r < 0) {
      RTC_LOG(LS_ERROR) << "[hwenc] GPU-Bild: " << ffmpeg::FehlerText(r);
      stempel_.erase(pts);
      return WEBRTC_VIDEO_CODEC_ERROR;
    }
    hw_frame_->pts = sw_frame_->pts;
    hw_frame_->pict_type = sw_frame_->pict_type;
    hinein = hw_frame_;
    nullkopie::EncoderDirektGezaehlt();
  } else if (weg_ == Backend::kVaapi) {
    // Das Zielbild wird jedes Mal frisch geholt; ohne das vorherige Freigeben
    // hielte der Encoder Puffer fest, die er selbst noch braucht.
    api.av_frame_unref(hw_frame_);
    r = api.av_hwframe_get_buffer(hw_frames_, hw_frame_, 0);
    if (r < 0) {
      RTC_LOG(LS_ERROR) << "[hwenc] Hardware-Bildpuffer: " << ffmpeg::FehlerText(r);
      return WEBRTC_VIDEO_CODEC_ERROR;
    }
    r = api.av_hwframe_transfer_data(hw_frame_, sw_frame_, 0);
    if (r < 0) {
      RTC_LOG(LS_ERROR) << "[hwenc] Hochladen: " << ffmpeg::FehlerText(r);
      return WEBRTC_VIDEO_CODEC_ERROR;
    }
    hw_frame_->pts = sw_frame_->pts;
    hw_frame_->pict_type = sw_frame_->pict_type;
    hinein = hw_frame_;
  }
  const int64_t t3 = webrtc::TimeMicros();

  // Testschalter (Prüffall M6, test/neuaufsetzen_test.cc --erstes-bild-fehler):
  // HC_TEST_ERSTES_BILD_FEHLER=1 lässt das erste Bild nach jedem Öffnen an
  // dieser Stelle scheitern, wie ein Fehler aus send_frame.
  static const bool test_erstes_bild_fehler = [] {
    const char* e = std::getenv("HC_TEST_ERSTES_BILD_FEHLER");
    return e && std::strcmp(e, "1") == 0;
  }();
  if (test_erstes_bild_fehler && versuche_seit_oeffnen_ == 1) {
    RTC_LOG(LS_ERROR) << "[hwenc] send_frame: Testfehler (HC_TEST_ERSTES_BILD_FEHLER)";
    stempel_.erase(pts);
    return WEBRTC_VIDEO_CODEC_ERROR;
  }
  // Testschalter (hwenc.21): HC_TEST_SEND_FEHLER_AB=<n> lässt ab dem n-ten
  // Bild nach jedem Öffnen JEDES send_frame scheitern — für den Zähler unten.
  static const int64_t test_send_fehler_ab = [] {
    const char* e = std::getenv("HC_TEST_SEND_FEHLER_AB");
    return e ? std::atoll(e) : 0LL;
  }();
  if (test_send_fehler_ab > 0 && versuche_seit_oeffnen_ >= test_send_fehler_ab) {
    r = AVERROR(EIO);
  } else {
    r = api.avcodec_send_frame(ctx_, hinein);
  }
  if (r == AVERROR(EAGAIN)) {
    // ★ EAGAIN heißt „nimm erst die Ausgabe ab und schick DASSELBE Bild
    // nochmal" (Prüfbefund 19.09.2026). Es als Erfolg zu behandeln, hätte das
    // Bild stillschweigend verworfen — und mit ihm womöglich ein angefordertes
    // Keyframe.
    PaketeAbholen();
    r = api.avcodec_send_frame(ctx_, hinein);
  }
  if (r < 0) {
    RTC_LOG(LS_ERROR) << "[hwenc] send_frame: " << ffmpeg::FehlerText(r);
    stempel_.erase(pts);
    // ★★ hwenc.21 (05.12.2026): Bis hwenc.20 blieb ein dauerhaft scheiternder
    // Encoder offen — jedes Bild ein Fehler, kein Neuöffnen, kein Rückfall: das
    // Bild fror ein (denkbar nach Suspend mit ungültigem CUDA-/VA-Kontext).
    // Jetzt: nach 30 Fehlern in Folge zu und über den vorhandenen Wiederanlauf
    // neu öffnen; bricht er dreimal so zusammen, Software.
    ++send_fehler_in_folge_;
    if (send_fehler_in_folge_ == 1 || send_fehler_in_folge_ % 30 == 0)
      Protokoll("send_frame gescheitert (%d in Folge): %s", send_fehler_in_folge_,
                ffmpeg::FehlerText(r).c_str());
    if (send_fehler_in_folge_ >= 30) {
      send_fehler_in_folge_ = 0;
      CodecSchliessen();
      if (++send_zusammenbrueche_ >= 3) {
        Protokoll("Encoder: dreimal 30 Fehler in Folge — Software");
        return WEBRTC_VIDEO_CODEC_FALLBACK_SOFTWARE;
      }
      Protokoll("Encoder: 30 Fehler in Folge — schließen, neu öffnen (%d. Mal)",
                send_zusammenbrueche_);
      oeffnen_scheiterte_ = true;
      ++misslungene_versuche_;
    }
    return WEBRTC_VIDEO_CODEC_ERROR;
  }
  send_fehler_in_folge_ = 0;
  ++bilder_seit_oeffnen_;   // erst jetzt hat der Encoder ein Bild (M6)
  // Läuft er nach einem Zusammenbruch wieder 10 s (300 Bilder), zählt der nicht mehr.
  if (send_zusammenbrueche_ > 0 && bilder_seit_oeffnen_ >= 300) send_zusammenbrueche_ = 0;

  PaketeAbholen();

  // ★ 25.09.2026 (Haltoan: 40–55 ms je Bild, 90 % CPU und GPU): Wohin geht
  // die Zeit? Alle fünf Sekunden die Mittelwerte je Phase.
  const int64_t t4 = webrtc::TimeMicros();
  zeit_i420_us_ += t1 - t0;
  zeit_nv12_us_ += t2 - t1;
  zeit_hoch_us_ += t3 - t2;
  zeit_kod_us_ += t4 - t3;
  ++zeit_bilder_;
  const int64_t jetzt_ms = t4 / 1000;
  if (zeit_start_ms_ == 0) zeit_start_ms_ = jetzt_ms;
  if (jetzt_ms - zeit_start_ms_ >= 5000 && zeit_bilder_ > 0) {
    const double n = zeit_bilder_;
    Protokoll("Zeiten je Bild (%d Bilder, %dx%d, %s): I420 %.1f ms · NV12 %.1f ms · "
              "hochladen %.1f ms · kodieren+abholen %.1f ms · %s",
              zeit_bilder_, width_, height_,
              gpu ? "kam als GPU-Bild"
              : eingang->type() == webrtc::VideoFrameBuffer::Type::kI420
                  ? "kam als I420" : "musste gewandelt werden",
              zeit_i420_us_ / n / 1000.0, zeit_nv12_us_ / n / 1000.0,
              zeit_hoch_us_ / n / 1000.0, zeit_kod_us_ / n / 1000.0,
              SystemLage().c_str());
    zeit_i420_us_ = zeit_nv12_us_ = zeit_hoch_us_ = zeit_kod_us_ = 0;
    zeit_bilder_ = 0;
    zeit_start_ms_ = jetzt_ms;
  }
  return WEBRTC_VIDEO_CODEC_OK;
}

void HwH264Encoder::PaketeAbholen() {
  const auto& api = ffmpeg::Zugriff();
  while (true) {
    const int r = api.avcodec_receive_packet(ctx_, packet_);
    if (r == AVERROR(EAGAIN) || r == AVERROR_EOF) return;
    if (r < 0) {
      RTC_LOG(LS_ERROR) << "[hwenc] receive_packet: " << ffmpeg::FehlerText(r);
      return;
    }
    PaketAbliefern();
    api.av_packet_unref(packet_);
  }
}

void HwH264Encoder::PaketAbliefern() {
  {
    if (packet_->size > 0 && packet_->data) {
      encoded_image_.SetEncodedData(webrtc::EncodedImageBuffer::Create(
          packet_->data, static_cast<size_t>(packet_->size)));
      // Prüfbefund N3: die Maße des Kontexts, der das Paket erzeugt hat — beim
      // Größenwechsel leert `CodecOeffnen` den ALTEN Kontext, während
      // width_/height_ schon die neue Größe tragen.
      encoded_image_._encodedWidth = ctx_ ? ctx_->width : width_;
      encoded_image_._encodedHeight = ctx_ ? ctx_->height : height_;
      // Die Zeitangaben des Bildes, das DIESES Paket erzeugt hat.
      const auto es = stempel_.find(packet_->pts);
      const Stempel st = (es != stempel_.end()) ? es->second : Stempel();
      if (es != stempel_.end()) stempel_.erase(es);
      encoded_image_.SetRtpTimestamp(st.rtp);
      encoded_image_.ntp_time_ms_ = st.ntp;
      encoded_image_.capture_time_ms_ = st.render;
      encoded_image_.rotation_ = st.rotation;
      encoded_image_.content_type_ = bildschirm_
                                         ? webrtc::VideoContentType::SCREENSHARE
                                         : webrtc::VideoContentType::UNSPECIFIED;
      const bool ist_key = (packet_->flags & AV_PKT_FLAG_KEY) != 0;
      encoded_image_.SetFrameType(ist_key
                                      ? webrtc::VideoFrameType::kVideoFrameKey
                                      : webrtc::VideoFrameType::kVideoFrameDelta);
      // ★ EINMALIGE MESSUNG statt Annahme: Dass `pict_type = I` bei
      // h264_vaapi wirklich ein IDR erzwingt, ist dokumentiertes Verhalten,
      // aber vom Treiber abhängig. Bleibt die Marke aus, steht es im
      // Protokoll — sonst suchte man später an der falschen Stelle, warum ein
      // neu Hinzugekommener kein Bild bekommt.
      if (keyframe_angefordert_) {
        keyframe_angefordert_ = false;
        if (!ist_key && !keyframe_warnung_) {
          keyframe_warnung_ = true;
          RTC_LOG(LS_WARNING) << "[hwenc] Keyframe angefordert, aber ohne "
                                 "IDR-Marke zurueck — Treiber ignoriert pict_type";
        }
      }

      // ★ Der Parser liefert QP — ohne ihn fehlt der Gegenseite die Grundlage
      // für ihre Qualitätsmeldung, und unsere eigene Statistik zeigt Nullen.
      h264_parser_.ParseBitstream(webrtc::ArrayView<const uint8_t>(
          packet_->data, static_cast<size_t>(packet_->size)));
      encoded_image_.qp_ = h264_parser_.GetLastSliceQp().value_or(-1);

      webrtc::CodecSpecificInfo spezifisch;
      spezifisch.codecType = webrtc::kVideoCodecH264;
      spezifisch.codecSpecific.H264.packetization_mode = packetization_mode_;

      callback_->OnEncodedImage(encoded_image_, &spezifisch);
      bitrate_adjuster_.Update(static_cast<size_t>(packet_->size));
      // hwenc.11: Ausgabefenster (zwei Additionen, s. `LageAuswerten`).
      aus_bytes_jetzt_ += static_cast<uint64_t>(packet_->size);
      ++aus_bilder_jetzt_;
    }
  }
}

void HwH264Encoder::SetRates(
    const webrtc::VideoEncoder::RateControlParameters& parameters) {
  std::lock_guard<std::mutex> sperre(mutex_);
  if (parameters.bitrate.get_sum_bps() == 0) return;
  if (parameters.framerate_fps > 0) {
    framerate_ = static_cast<uint32_t>(parameters.framerate_fps);
  }
  bitrate_adjuster_.SetTargetBitrateBps(parameters.bitrate.get_sum_bps());
  const uint32_t neu = bitrate_adjuster_.GetAdjustedBitrateBps();
  // ★ Messung (21.09.2026): jede Vorgabe, die sich um mehr als ein Zehntel
  // vom letzten Eintrag unterscheidet, sonst höchstens alle fünf Sekunden.
  {
    static uint32_t zuletzt_gefordert = 0;
    static int64_t zuletzt_ms = 0;
    const uint32_t gefordert = parameters.bitrate.get_sum_bps();
    const int64_t jetzt_ms = webrtc::TimeMillis();
    const uint32_t g = std::max(gefordert, zuletzt_gefordert);
    const uint32_t k = std::min(gefordert, zuletzt_gefordert);
    if ((g - k) * 10 > g || jetzt_ms - zuletzt_ms >= 5000) {
      Protokoll("SetRates: WebRTC fordert %u kbit/s @%.1f fps  -> nach Ausgleich %u  "
                "(Encoder steht auf %u, max %u)%s",
                gefordert / 1000, parameters.framerate_fps, neu / 1000,
                target_bitrate_bps_ / 1000, max_bitrate_bps_ / 1000,
                ctx_ ? "" : "  [kein Kontext]");
      zuletzt_gefordert = gefordert;
      zuletzt_ms = jetzt_ms;
    }
  }
  if (!ctx_ || neu == 0 || target_bitrate_bps_ == 0) return;

  // ★ Die beiden Wege verhalten sich hier UNTERSCHIEDLICH (Prüfbefund
  // 19.09.2026):
  //
  //  * NVENC liest `bit_rate` vor jedem Bild neu und stellt sich selbst um.
  //    Ein Schreiben genügt — den Encoder neu aufzusetzen wäre teurer,
  //    riskanter (die Sitzung kann beim Öffnen scheitern) und brächte nichts.
  //  * h264_vaapi baut seine Ratensteuerung beim Öffnen EINMAL auf; ein
  //    späteres Schreiben bleibt wirkungslos. Die Staukontrolle würde also auf
  //    400 kbit/s drosseln, während weiter die alte Rate herausliefe —
  //    Warteschlange voll, Verluste, Schätzung sinkt weiter.
  const uint32_t gross = std::max(neu, target_bitrate_bps_);
  const uint32_t klein = std::min(neu, target_bitrate_bps_);
  // ★★ GEMESSEN 21.09.2026 (Tims Freigabe am Kabel, `hwenc.log` + `send.log`):
  // Mit „ein Viertel Abweichung, alle drei Sekunden" setzte sich der Encoder in
  // 80 Sekunden FÜNFMAL neu auf (1244 → 1859 → 930 → 495 → 285 → 703 kbit/s).
  // Jedes Neu-Aufsetzen kostet ein Vollbild — das fraß genau die Bandbreite,
  // die die Schätzung zum Wachsen brauchte. Seitdem ABWÄRTS erst bei doppelter
  // Abweichung (auf den ausgeglichenen Wert bezogen, wie bisher).
  // ★ hwenc.11: … und nur, wenn die ROHE Forderung unter dem Encoder-Ziel
  // liegt. Ohne diese Bedingung änderte sich nichts (der Ausgleicher geht nie
  // unter 0,5× der Forderung, also ist neu < Ziel/2 nur mit Forderung < Ziel
  // möglich) — bis auf eine Rundungslücke: Der Ausgleicher schneidet 0,5×F
  // ab, bei ungeradem F ist 2 × ⌊F/2⌋ = F − 1 < F. Seit der
  // Unterschuss-Ausgleich das Ziel bis an die Forderung heben darf (Ziel = F),
  // hätte ein Vollbild, das den Ausgleicher an seine Untergrenze drückt, ein
  // sofortiges „runter" ausgelöst.
  const bool runter = neu < target_bitrate_bps_ && gross > klein * 2 &&
                      parameters.bitrate.get_sum_bps() < target_bitrate_bps_;
  // ★★ 25.09.2026 (Haltoan, Linux-Stream matschig, hwenc.log): VA-API startete
  // mit 947 kbit/s, WebRTC forderte danach 1689 — das 1,78-Fache, also KEIN
  // doppelter Sprung, und der Encoder blieb für immer auf 947. AUFWÄRTS jetzt
  // ab dem 1,5-Fachen — aber gemessen an der ROHEN Forderung gegen die rohe
  // Forderung beim letzten Öffnen. Der Ausgleicher schwankt von selbst
  // zwischen 0,5× und 0,95× (ein Vollbild drückt ihn nach unten); auf ihn
  // bezogen hätte 1,5× den Kreis vom 21.09. wieder geöffnet (Prüfbefund M1).
  const uint32_t gefordert = parameters.bitrate.get_sum_bps();
  const bool hoch_sprung = static_cast<uint64_t>(gefordert) * 2 >=
                           static_cast<uint64_t>(gefordert_offen_) * 3;
  // ★★ Und die BILDRATE: VA-API verteilt die CBR-Rate auf die Bildrate beim
  // Öffnen. Geöffnet mit 60, geliefert ~22 → gesendet ein Drittel (gemessen
  // 204–411 kbit/s bei 947 Ziel). Weicht die gemeldete Eingangsrate ab — und
  // das DURCHGEHEND in dieselbe Richtung, sonst setzte ein Bildschirm zwischen
  // Ruhe, Tippen und Scrollen laufend neu auf (Prüfbefund M2) —, mit der
  // echten neu aufsetzen. Schwelle und Folge seit hwenc.10: s. `LageAuswerten`.
  const uint32_t fz = std::clamp<uint32_t>(framerate_, std::min<uint32_t>(20, max_fps_),
                                           std::max<uint32_t>(max_fps_, 20));
  const int64_t jetzt = webrtc::TimeMillis();

  if (weg_ == Backend::kNvenc) {
    target_bitrate_bps_ = neu;
    if (max_bitrate_bps_ < target_bitrate_bps_) {
      max_bitrate_bps_ = target_bitrate_bps_ * 2;
    }
    // Dieselbe Rechnung wie beim Öffnen: Spitze am Ziel, nicht am Deckel.
    ctx_->bit_rate = target_bitrate_bps_;
    ctx_->rc_max_rate = target_bitrate_bps_;
    ctx_->rc_buffer_size = static_cast<int>(target_bitrate_bps_ / 2);
    return;
  }

  // ★★ 23.10.2026 (hwenc.10, jimtonics, Intel Arc/Meteor Lake, iHD 26.3.5,
  // hwenc.log): Freigabe 1728x1072. Nach dem Anlauf stand VA-API auf 1343
  // kbit/s @49; danach forderte WebRTC ZWEI MINUTEN LANG 1692–1926 kbit/s
  // @53–57, und der Encoder blieb auf 1343 — 1926/1343 = 1,43 < 1,5, und
  // 57/49 = 1,16 < 1,5. Intels CBR unterschießt (gesendet ~1,2 Mbit/s), die
  // Schätzung wächst app-limitiert nur bis ~1,5× des Gesendeten: Teufelskreis,
  // dauerhaft Blöcke. Deshalb zusätzlich die zeitbasierten Folgen (aufwärts
  // ab 1,2× für 3 s, Bildrate ab 1,15× für 3 s) — Einzelheiten und warum sie
  // den Kreis vom 21.09. NICHT wieder öffnen in `LageAuswerten`.
  forderung_roh_ = gefordert;
  fz_zuletzt_ = fz;
  bool hoch_folge = false;
  bool bildrate = false;
  bool unterschuss = false;
  LageAuswerten(jetzt, &hoch_folge, &bildrate, &unterschuss);
  const bool hoch = hoch_sprung || hoch_folge;
  // Steigt die Bildrate, schießt die Rate über — dann nicht zehn, sondern
  // höchstens drei Sekunden warten.
  const bool bildrate_hoch = bildrate && bildrate_richtung_ > 0;
  // hwenc.11: Unterschuss-Ausgleich (s. `LageAuswerten`, Abschnitt 3) zählt
  // wie die Folge aufwärts — nie zusammen mit „runter".
  const bool unterschuss_hoch = unterschuss && !runter;
  const bool sprung = hoch || runter || bildrate || unterschuss_hoch;

  // VA-API: wirklich neu aufsetzen. Das kostet ein Keyframe, deshalb nur bei
  // echten Sprüngen (s. oben: hoch ab 1,5× sofort oder ab 1,2× nach 3 s,
  // runter ab 2×, Bildrate ab 1,15× nach 3 s) UND mit Sperrzeit: zehn
  // Sekunden, aufwärts in der Folge fünf, Bildrate aufwärts drei. Kleine
  // Wellen fängt der Ausgleicher ab.
  // ★ 17.10.2026 (Haltoan, hwenc.log 16.10.): Jede Freigabe öffnete mit
  // 290 kbit/s und blieb dort zehn Sekunden (20:38:23 → 20:38:33 → 1900) —
  // zehn Sekunden Matsch bei jedem Start. In der Anlaufphase darf es deshalb
  // alle zwei Sekunden HOCH gehen; ein Vollbild kostet bei diesen Raten wenig.
  // Abwärts bleibt es bei zehn Sekunden (der Kreis vom 21.09.).
  // ★★ O34: Das Fenster heißt jetzt Rampe und dauert 60 s (Jim: die Schätzung
  // stieg 100 s lang alle 2 s um 15 %, der Encoder hing einen Schritt
  // hinterher). Die Schwelle 1,1× ohne Haltezeit liefert `LageAuswerten` als
  // `hoch_folge`; hier nur die Sperre von 2 s.
  const bool im_anlauf = hoch && !runter && jetzt < rampe_bis_ms_;
  const int64_t sperrzeit_ms = im_anlauf                                ? ratenregeln::kRampeSperreMs
                               : bildrate_hoch                          ? 3000
                               : (hoch_folge || unterschuss) && !runter ? 5000
                                                                        : 10000;
  if (!sprung) {
    // Die Lage hat sich beruhigt: ein gemerkter Sprung gilt nicht mehr.
    aufsetzen_ausstehend_ = false;
    return;
  }
  if (jetzt - letztes_aufsetzen_ms_ < sperrzeit_ms) {
    // ★★ 09.10.2026: merken statt verwerfen — `Encode` holt es nach.
    aufsetzen_ausstehend_ = true;
    ausstehend_gefordert_ = gefordert;
    ausstehend_fz_ = fz;
    ausstehend_hoch_ = hoch;
    ausstehend_runter_ = runter;
    ausstehend_bildrate_ = bildrate;
    ausstehend_folge_ = hoch_folge && !hoch_sprung;
    ausstehend_nur_folge_ = !hoch_sprung && !runter;
    ausstehend_sperre_ms_ = sperrzeit_ms;
    return;
  }
  aufsetzen_ausstehend_ = false;
  VaapiNeuAufsetzen(unterschuss_hoch ? std::max(neu, UnterschussZiel()) : neu, gefordert,
                    hoch, runter, bildrate, hoch_folge && !hoch_sprung, fz, jetzt, "",
                    unterschuss_hoch ? gesendet_bps_ : 0);
}

void HwH264Encoder::AusgabeFensterLeeren() {
  for (int i = 0; i < kAusFaecher; ++i) {
    aus_bytes_[i] = 0;
    aus_bilder_[i] = 0;
  }
  aus_bytes_jetzt_ = 0;
  aus_bilder_jetzt_ = 0;
  aus_index_ = 0;
  aus_volle_ = 0;
  aus_beginn_ms_ = 0;
  gesendet_bps_ = 0;
  gesendet_bilder_5s_ = 0;
  unterschuss_seit_ms_ = 0;
}

uint32_t HwH264Encoder::UnterschussZiel() const {
  const uint64_t z = target_bitrate_bps_;
  const uint64_t f = forderung_roh_;
  const uint64_t g = gesendet_bps_;
  // Ziel × (Ziel / gesendet): was der Treiber bei gleichbleibendem
  // Unterschuss-Faktor bräuchte, um das bisherige Ziel wirklich zu liefern.
  uint64_t soll = g > 0 ? z * z / g : f;
  soll = std::min(soll, f);                          // NIE über die Forderung
  soll = std::max(soll, z * 11 / 10);                // sonst Vollbild für nichts
  soll = std::min(soll, f);                          // auch die Untergrenze nie über F
  return static_cast<uint32_t>(soll);
}

void HwH264Encoder::LageAuswerten(int64_t jetzt, bool* hoch_folge, bool* bildrate,
                                  bool* unterschuss) {
  *hoch_folge = false;
  *bildrate = false;
  *unterschuss = false;

  // ── 0. GESENDETE RATE (hwenc.11) ──
  // Fünf Sekundenfächer; das laufende Fach füllt `PaketeAbholen`. Ist eine
  // Sekunde um, wandert es in den Ring. Erst wenn alle fünf Fächer nach dem
  // letzten Öffnen voll sind, gibt es eine Zahl. ★ Das ERSTE volle Fenster
  // enthält noch das Vollbild des Öffnens (Prüfbefund N1) — es misst also
  // eher zu hoch, und ein Unterschuss wird dann später erkannt, nie
  // fälschlich. Stand `Encode` länger als das Fenster still (Freigabe
  // pausiert), beginnt die Zählung von vorn.
  if (aus_beginn_ms_ == 0) {
    aus_beginn_ms_ = jetzt;
  } else if (jetzt - aus_beginn_ms_ > (kAusFaecher + 1) * 1000LL) {
    AusgabeFensterLeeren();
    aus_beginn_ms_ = jetzt;
  }
  while (jetzt - aus_beginn_ms_ >= 1000) {
    aus_bytes_[aus_index_] = aus_bytes_jetzt_;
    aus_bilder_[aus_index_] = aus_bilder_jetzt_;
    aus_bytes_jetzt_ = 0;
    aus_bilder_jetzt_ = 0;
    aus_index_ = (aus_index_ + 1) % kAusFaecher;
    if (aus_volle_ < kAusFaecher) ++aus_volle_;
    aus_beginn_ms_ += 1000;
    if (aus_volle_ >= kAusFaecher) {
      uint64_t bytes = 0;
      uint32_t bilder = 0;
      for (int i = 0; i < kAusFaecher; ++i) {
        bytes += aus_bytes_[i];
        bilder += aus_bilder_[i];
      }
      gesendet_bps_ = static_cast<uint32_t>(bytes * 8 / kAusFaecher);
      gesendet_bilder_5s_ = bilder;
    }
  }

  // ── 1. AUFWÄRTS IN DER FOLGE ──
  // Die ROHE Forderung (nicht der Ausgleicher, Prüfbefund M1) liegt seit
  // mindestens drei Sekunden DURCHGEHEND bei ≥ 1,2× der Forderung beim
  // letzten Öffnen. Eine einzige Meldung darunter setzt die Uhr zurück.
  //
  // ★ WARUM ZEIT STATT „DREI SetRates IN FOLGE": WebRTC meldet eine geänderte
  // Eingangsbildrate bis zu jedes Bild (dann wären drei Meldungen 50 ms —
  // eine Scroll-Spitze), eine stehende Forderung dagegen gar nicht mehr
  // (dann käme die dritte nie). Drei Sekunden durchgehend sind beides
  // zugleich: robuster gegen Spitzen und sicher erreichbar, weil auch
  // `Encode` hier vorbeikommt.
  //
  // ★ WARUM DAS DEN KREIS VOM 21.09. NICHT WIEDER ÖFFNET: Der Kreis lief
  // ABWÄRTS (930 → 495 → 285), jedes Vollbild drückte die Schätzung, und der
  // Encoder folgte ihr nach unten. Abwärts bleibt unverändert (2×, 10 s).
  // Aufwärts setzt die Folge `gefordert_offen_` auf die neue Forderung; der
  // nächste Schritt braucht wieder echte 20 % Wachstum über drei Sekunden —
  // höchstens ein Schritt je fünf Sekunden, und nur, solange die Schätzung
  // tatsächlich steigt.
  //
  // Zusätzlich muss der AUSGEGLICHENE Wert mindestens 10 % über dem
  // Encoder-Ziel liegen. Sonst ergäbe `max(neu, Ziel)` in
  // `VaapiNeuAufsetzen` dieselbe Rate — ein Vollbild für nichts.
  //
  // In der Anlaufphase gilt nur der bisherige 1,5×-Sprung mit 2-s-Sperre
  // (17.10.); die Uhr läuft aber schon mit.
  //
  // ★★ O34 (Jim, Bündel 120): In den ersten 60 s (RAMPE) zusätzlich SOFORT ab
  // 1,1× der Forderung beim Öffnen, ohne Haltezeit — die Schätzung hebt alle
  // ~2 s um ~15 %, und wer der Rampe hinterherläuft, bremst sie (app-limitiert
  // wächst sie nur mit dem, was gesendet wird). Die Sperre von 2 s begrenzt
  // die Vollbilder (`SetRates`/`Encode`). Regel und Begründung der Schwelle
  // in `ratenregeln.h`. Abwärts unberührt.
  const bool ueber = gefordert_offen_ > 0 &&
                     static_cast<uint64_t>(forderung_roh_) * 5 >=
                         static_cast<uint64_t>(gefordert_offen_) * 6;
  if (!ueber) {
    hoch_seit_ms_ = 0;
  } else if (hoch_seit_ms_ == 0) {
    hoch_seit_ms_ = jetzt;
  }
  if (jetzt < rampe_bis_ms_) {
    *hoch_folge = ratenregeln::RampeHoch(forderung_roh_, gefordert_offen_,
                                         bitrate_adjuster_.GetAdjustedBitrateBps(),
                                         target_bitrate_bps_);
  }
  if (!*hoch_folge && ueber && jetzt >= anlauf_bis_ms_ && jetzt - hoch_seit_ms_ >= kFolgeMs) {
    const uint32_t neu = bitrate_adjuster_.GetAdjustedBitrateBps();
    *hoch_folge = static_cast<uint64_t>(neu) * 10 >=
                  static_cast<uint64_t>(target_bitrate_bps_) * 11;
  }

  // ── 2. BILDRATE ──
  // Bis hwenc.9: Abweichung ab 1,5× bei drei Meldungen in Folge. jimtonics
  // lieferte 56–57 fps bei @49 geöffnet (1,14–1,16) — zwei Minuten lang nie
  // ausgelöst, und der Encoder verteilte die Rate auf zu wenige Bilder.
  // Jetzt: Beginn ab 1,15×, gehalten bis 1,10× (sonst risse 56/49 = 1,143
  // die Uhr bei jeder zweiten Meldung ab), durchgehend drei Sekunden.
  // Sperrzeit aufwärts 3 s, abwärts unverändert 10 s (s. `SetRates`).
  const uint64_t fz = fz_zuletzt_;
  const uint64_t fo = std::max<uint32_t>(1, framerate_offen_);
  int richtung = 0;
  if (fz * 100 >= fo * 115) {
    richtung = 1;
  } else if (fo * 100 >= fz * 115) {
    richtung = -1;
  } else if (bildrate_richtung_ > 0 && fz * 100 >= fo * 110) {
    richtung = 1;    // Hysterese: eine laufende Folge hält bis 1,10×
  } else if (bildrate_richtung_ < 0 && fo * 100 >= fz * 110) {
    richtung = -1;
  }
  if (richtung != bildrate_richtung_) {
    bildrate_richtung_ = richtung;
    bildrate_seit_ms_ = richtung != 0 ? jetzt : 0;
  }
  *bildrate = richtung != 0 && jetzt - bildrate_seit_ms_ >= kFolgeMs;

  // ── 3. UNTERSCHUSS-AUSGLEICH (hwenc.11) ──
  // ★★ jimtonics 23.10., Intel Meteor Lake, iHD: Nach einem 3-s-Netzstillstand
  // (22:51:43) stand der Encoder ab 22:53:28 auf 793 kbit/s. Intels CBR gab
  // davon ~610 aus (0,76–0,78×, send.log). Die app-limitierte Schätzung wuchs
  // nur bis ~1,6× des Gesendeten (bwe 988k), die Forderung blieb bei 957 —
  // unter der Folge-Schwelle 1,2 × 997 = 1196. Fünfeinhalb Minuten Matsch,
  // gelöst erst zufällig durch einen Bildraten-Neuaufsatz um 22:57:13. Die
  // Prüfung von hwenc.10 hatte genau das vorhergesagt (N1: ab Unterschuss
  // ≲ 0,78 trägt die Folge nicht mehr).
  //
  // Die Lage: WebRTC fordert MEHR (≥ 1,1× Encoder-Ziel), der Encoder liefert
  // WENIGER (< 0,85× Ziel, gemessen über 5 s), aber nicht fast nichts
  // (≥ 0,5× Ziel), es kommen ≥ 15 Bilder/s, und das letzte „runter" liegt
  // ≥ 20 s zurück — durchgehend fünf Sekunden, Anlaufphase vorbei. Dann neu
  // aufsetzen auf
  // min(Forderung, Ziel × Ziel / gesendet), mindestens 1,1× Ziel, NIE über
  // die rohe Forderung (`UnterschussZiel`).
  //
  // ★ WARUM KEIN STATISCHER BILDSCHIRM AUSLÖST: ANNAHME (nicht gemessen):
  // Ein ruhender Bildschirm liefert nur 1–5 Bilder/s (Bildraten-Tor). Darauf
  // allein ist kein Verlass — ein Capturer kann auch unveränderte Bilder mit
  // voller Rate schicken, eine ruhende Kamera tut es sicher (Prüfbefund M1).
  // Deshalb die Untergrenze gesendet ≥ 0,5× Ziel: Intels Unterschuss lag
  // gemessen bei 0,76–0,78×, ruhiger Inhalt gibt nahe 0 aus. Selbst wenn es
  // auslöst: Das Ziel steigt höchstens bis an die Forderung, danach braucht
  // der nächste Schritt wieder 10 % MEHR Forderung, also echtes Wachstum.
  //
  // ★ 20 s NACH EINEM „runter" GESPERRT (Prüfbefund M2): Direkt nach einem
  // Stau springt die Schätzung noch. Am Log: 22:53:28 runter auf 793, eine
  // Hebung wäre um ~22:53:38 gekommen, und um 22:53:39 fiel die Forderung
  // auf 525. Gilt auch für den Merk-/Nachholpfad, weil beide nur über
  // diese Lage gehen.
  //
  // ★ WARUM KEINE NEUE ÜBERLAST: Das Ziel bleibt ≤ Forderung, und die
  // Forderung ist das, was die Staukontrolle freigibt. Ein Treiber, der
  // trifft oder überschießt, löst nie aus (gesendet ≥ 0,85× Ziel).
  //
  // ★ DER KREIS VOM 21.09. lief abwärts; hier geht es nur aufwärts, höchstens
  // alle ~10 s (5 s Fenster nach dem Öffnen + 5 s Lage), nach einem „runter"
  // frühestens nach 20 s, und abwärts gilt weiter 2× / 10 s.
  {
    const uint64_t z = target_bitrate_bps_;
    const bool lage = jetzt >= anlauf_bis_ms_ && gesendet_bps_ > 0 && z > 0 &&
                      gesendet_bilder_5s_ >= 15u * kAusFaecher &&
                      (runter_ms_ == 0 || jetzt - runter_ms_ >= kNachRunterMs) &&
                      static_cast<uint64_t>(forderung_roh_) * 10 >= z * 11 &&
                      static_cast<uint64_t>(gesendet_bps_) * 100 < z * 85 &&
                      static_cast<uint64_t>(gesendet_bps_) * 2 >= z;
    if (!lage) {
      unterschuss_seit_ms_ = 0;
    } else if (unterschuss_seit_ms_ == 0) {
      unterschuss_seit_ms_ = jetzt;
    }
    *unterschuss = lage && jetzt - unterschuss_seit_ms_ >= kUnterschussMs &&
                   UnterschussZiel() > target_bitrate_bps_;
  }

  // ── 4. DIAGNOSE „Encoder haengt" ──
  // Liegen rohe Forderung und Encoder-Ziel länger als zehn Sekunden um mehr
  // als 30 % auseinander UND geht dabei weniger als 0,8× der Forderung
  // hinaus, steht es im hwenc.log — höchstens alle 30 s. Genau diese Lage war
  // bei jimtonics nur aus 2 Minuten SetRates-Zeilen herauszurechnen. (Der
  // Ausgleicher allein macht 5–50 % Abstand; die Zeile ist ein Hinweis, kein
  // Fehler.)
  // ★★ O34 (3): Jim 23:01:19 „Forderung 908, Encoder 1306, gesendet 1030" —
  // der Encoder sendete MEHR als gefordert, kein Hänger, trotzdem gemeldet.
  // Seitdem zählt die GESENDETE Rate (`ratenregeln::HaengtLage`); ohne volles
  // Fenster (nach jedem Öffnen 5 s, in der Rampe also nie) keine Meldung.
  const bool klafft = ratenregeln::HaengtLage(forderung_roh_, target_bitrate_bps_,
                                              gesendet_bps_);
  if (!klafft) {
    haengt_seit_ms_ = 0;
  } else if (haengt_seit_ms_ == 0) {
    haengt_seit_ms_ = jetzt;
  } else if (jetzt - haengt_seit_ms_ >= 10000 &&
             jetzt - haengt_gemeldet_ms_ >= 30000) {
    haengt_gemeldet_ms_ = jetzt;
    Protokoll("Encoder haengt: Forderung %u kbit/s @%u, Encoder %u kbit/s @%u, "
              "gesendet %u kbit/s = %u %% der Forderung seit %lld s",
              forderung_roh_ / 1000, fz_zuletzt_, target_bitrate_bps_ / 1000,
              framerate_offen_, gesendet_bps_ / 1000,
              static_cast<unsigned>(static_cast<uint64_t>(gesendet_bps_) * 100 /
                                    std::max<uint32_t>(1, forderung_roh_)),
              static_cast<long long>((jetzt - haengt_seit_ms_) / 1000));
  }
}

void HwH264Encoder::VaapiNeuAufsetzen(uint32_t neu, uint32_t gefordert, bool hoch,
                                      bool runter, bool bildrate, bool folge,
                                      uint32_t fz, int64_t jetzt, const char* wie,
                                      uint32_t unterschuss_gesendet) {
  // Nur ABWÄRTS darf die Rate sinken. Löst „hoch" oder „bildrate" aus,
  // während der Ausgleicher gerade von einem Überschuss gedrückt ist, bliebe
  // sonst weniger als vorher (Prüfbefunde M1/M2).
  const uint32_t soll = runter ? neu : std::max(neu, target_bitrate_bps_);
  // hwenc.11: „unterschuss, gesendet X von Y" — Y ist das bisherige Ziel.
  char unterschuss[64] = "";
  if (unterschuss_gesendet > 0) {
    std::snprintf(unterschuss, sizeof(unterschuss), "%sunterschuss, gesendet %u von %u",
                  bildrate ? " " : "", unterschuss_gesendet / 1000,
                  target_bitrate_bps_ / 1000);
  }
  Protokoll("VA-API %sneu aufsetzen: %u -> %u kbit/s, @%u -> @%u fps (%s%s%s%s%s, gefordert %u, "
            "beim letzten Oeffnen %u, %lld ms seit dem letzten)",
            wie, target_bitrate_bps_ / 1000, soll / 1000, framerate_offen_, fz,
            hoch ? "hoch " : "",
            // O34: in der Rampe heißt die Folge im Protokoll „(Rampe)".
            folge ? (jetzt < rampe_bis_ms_ ? "(Rampe) " : "(Folge) ") : "",
            runter ? "runter " : "",
            bildrate ? "bildrate" : "", unterschuss, gefordert / 1000,
            gefordert_offen_ / 1000, static_cast<long long>(jetzt - letztes_aufsetzen_ms_));
  target_bitrate_bps_ = soll;
  gefordert_offen_ = gefordert;
  // hwenc.11 (Prüfbefund M2): Uhr für die Unterschuss-Sperre nach „runter".
  if (runter) runter_ms_ = jetzt;
  // Neue Bezugswerte — alle Uhren beginnen von vorn.
  bildrate_richtung_ = 0;
  bildrate_seit_ms_ = 0;
  hoch_seit_ms_ = 0;
  if (max_bitrate_bps_ < target_bitrate_bps_) {
    max_bitrate_bps_ = target_bitrate_bps_ * 2;
  }
  if (CodecOeffnen() != WEBRTC_VIDEO_CODEC_OK) {
    // Nicht schlimmer machen als nötig: Der Wiederanlauf in `Encode` fängt es
    // auf, und scheitert auch der, übernimmt der Software-Rückfall.
    oeffnen_scheiterte_ = true;
    ++misslungene_versuche_;
    RTC_LOG(LS_ERROR) << "[hwenc] Neu-Aufsetzen nach Ratenwechsel misslungen";
    Protokoll("FEHLER: Neu-Aufsetzen nach Ratenwechsel misslungen (Versuch %d)",
              misslungene_versuche_);
  }
}

webrtc::VideoEncoder::EncoderInfo HwH264Encoder::GetEncoderInfo() const {
  webrtc::VideoEncoder::EncoderInfo info;
  info.implementation_name = weg_ == Backend::kNvenc ? "HoneyCord NVENC"
                                                     : "HoneyCord VA-API";
  info.is_hardware_accelerated = true;
  // ★ Die Hardware braucht gerade Maße — 16 ist die sichere Zahl für H.264
  // (Makroblock). Ohne diese Angabe schickt WebRTC ungerade Größen, und der
  // Treiber schneidet stillschweigend ab.
  info.requested_resolution_alignment = 16;
  // ★ Null-Kopie (08.11.2026): VA-API nimmt GPU-Bilder des Bildschirm-
  // Aufnehmers direkt. Ohne diese Angabe liest WebRTC sie VOR dem Encoder
  // zurück (VideoStreamEncoder, ToI420) — genau der Weg, der wegfallen soll.
  // Alles andere (Kamera, I420) nimmt Encode() wie bisher.
  info.supports_native_handle = weg_ == Backend::kVaapi && nullkopie::Aktiv();
  // ★★ GEMESSEN 21.09.2026 auf dem UM890 (drei Läufe, Netz gut wie schlecht):
  // Der Bildschirm-Capturer lieferte 54–57 Bilder/s, dieser Encoder brauchte
  // 6–9 ms je Bild — und kodiert wurden 7 bis 9. Die Bilder verwarf WebRTC
  // SELBST, zwischen Capturer und Encoder: Mit `has_trusted_rate_controller =
  // false` schaltet es seinen eigenen Frame-Dropper vor, der Bilder wegwirft,
  // sobald der Encoder mehr Bytes liefert, als die geschätzte Bandbreite
  // hergibt. Die Schätzung hing bei 16–336 kbit/s bei erlaubten 24 000 — das
  // Henne-Ei aus #102: Wer nichts sendet, dem wird nichts zugestanden.
  //
  // Der Windows-Encoder des Forks (`src/win/msdkvideoencoder.cc`) meldet
  // `true` und `ScalingSettings::kOff` — dort gehen 99 % der Bilder durch.
  // Beim Bau am 19.09. hatte ich die vorsichtige Einstellung gewählt, ohne
  // das Vorbild anzusehen. `true` ist hier auch WAHR: VA-API und NVENC regeln
  // die Rate selbst (CBR/VBR im Treiber), und `SetRates` reicht Bitrate und
  // Bildrate an sie durch. Den Qualitäts-Skalierer braucht es ebenso nicht —
  // die Auflösungsstufen wählt der Client (Stufe 1080p60 usw.), nicht WebRTC.
  info.has_trusted_rate_controller = true;
  info.scaling_settings = webrtc::VideoEncoder::ScalingSettings::kOff;
  return info;
}

}  // namespace libwebrtc
