/*
  ESP32 SD File Server with Captive Portal (first boot) and AP fallback
  - Shares one SD card with a second MCU (RP2040) using a GPIO "lock" line.
  - First boot (no saved Wi‑Fi) => starts AP "PS2_Setup" + Captive Portal for Wi‑Fi setup.
  - After Wi‑Fi is configured => serves at http://ps2.local via mDNS.
  - Auto AP fallback: if STA cannot connect, starts AP again (with captive portal) until credentials work.
  - File manager: list, download, upload, rename, delete.
  - No SPIFFS used. Wi‑Fi creds stored in NVS via Preferences.

  Tested with Arduino-ESP32 core 2.0.x.

  ==== Wiring/Defines ====
  - SD over SPI. Define pins according to your hardware. Make sure the RP2040 also tri-states SPI when "SD_LOCK_PIN" is released.
  - SD_LOCK_PIN: Output LOW => ESP32 owns SD; Input (RP2040 pull-up) => RP2040 may use SD.
*/

#include <Arduino.h>
#include <WiFi.h>
#include <WebServer.h>
#include <DNSServer.h>
#include <ESPmDNS.h>
#include <SPI.h>
#include <SD.h>
#include <Preferences.h>
#include <esp_wifi.h>
#include "logo_png.h"
#include <cctype>

// ----------------- User Config -----------------
// SD sharing
#define SD_LOCK_PIN   15   // GPIO to request SD ownership (LOW = ESP32 owns)
#define SD_CS_PIN      5   // SD chip select
#define MOSI_PIN      23   // SPI MOSI
#define MISO_PIN      19   // SPI MISO
#define SCK_PIN       18   // SPI SCK

// Wi‑Fi / AP
static const char* AP_SSID = "PS2_Setup";     // Captive AP SSID
static const char* AP_PASS = "";              // Open AP (optional: set a password)
static const char* MDNS_NAME = "ps2";         // => http://ps2.local
static const uint32_t WIFI_CONNECT_TIMEOUT_MS = 20000;  // 20s

// Upload
static const size_t MAX_UPLOAD_BYTES = 64UL * 1024UL * 1024UL; // 64 MB safety

// ----------------- Globals -----------------
Preferences prefs;               // NVS for Wi‑Fi creds
WebServer server(80);
DNSServer dns;

String captiveStatusMessage;
bool captiveStatusIsError = false;

wifi_err_reason_t lastDisconnectReason = WIFI_REASON_UNSPECIFIED;
bool lastDisconnectReasonValid = false;
uint8_t skipStaDisconnectEvents = 0;

// base64 decoder + logo handler (moved here so the handler is defined before registration)
static inline int b64val(char c) {
  if (c >= 'A' && c <= 'Z') return c - 'A';
  if (c >= 'a' && c <= 'z') return c - 'a' + 26;
  if (c >= '0' && c <= '9') return c - '0' + 52;
  if (c == '+') return 62;
  if (c == '/') return 63;
  return -1;
}

size_t base64_decode_mem(const char* in, size_t in_len, uint8_t* out) {
  size_t i = 0, o = 0;
  while (i < in_len) {
    int v[4] = {-1,-1,-1,-1};
    int count = 0;
    for (int k = 0; k < 4 && i < in_len; ++i) {
      char c = in[i];
      if (isspace((unsigned char)c)) continue;
      v[k] = b64val(c);
      if (v[k] >= 0) count++;
      else if (c == '=') v[k] = 0;
      else { /* skip non-base64 */ v[k] = 0; }
    }
    if (count == 0) break;
    out[o++] = (v[0] << 2) | (v[1] >> 4);
    if (v[2] != 0 || (i>0 && in[i-1] != '=')) {
      out[o++] = ((v[1] & 0x0F) << 4) | (v[2] >> 2);
    }
    if (v[3] != 0 || (i>1 && in[i-1] != '=' && in[i-2] != '=')) {
      out[o++] = ((v[2] & 0x03) << 6) | v[3];
    }
  }
  return o;
}

void handleLogo() {
  server.sendHeader("Cache-Control", "public, max-age=31536000, immutable");
  server.setContentLength(logo_small_png_len);
  server.send(200, "image/png", "");               // Header
  server.client().write_P((const char*)logo_small_png, logo_small_png_len); // Body
}


bool captiveActive = false;
bool sdReady = false;
// Temporary: disable actual SD access for UI / layout checks
#define SKIP_SD 1

// ----------------- Helpers -----------------
struct WifiCreds { String ssid; String pass; };

WifiCreds loadCreds() {
  WifiCreds c;
  prefs.begin("wifi", true);
  c.ssid = prefs.getString("ssid", "");
  c.pass = prefs.getString("pass", "");
  prefs.end();
  return c;
}

void saveCreds(const String& ssid, const String& pass) {
  prefs.begin("wifi", false);
  prefs.putString("ssid", ssid);
  prefs.putString("pass", pass);
  prefs.end();
}

void drainSkippedDisconnects(uint32_t timeoutMs = 200) {
  uint32_t start = millis();
  while (skipStaDisconnectEvents > 0 && millis() - start < timeoutMs) {
    delay(1);
  }
  skipStaDisconnectEvents = 0;
}

void claimSD() {
  pinMode(SD_LOCK_PIN, OUTPUT);
  digitalWrite(SD_LOCK_PIN, LOW);   // tell RP2040 to wait
  // start SPI usage
  SPI.begin(SCK_PIN, MISO_PIN, MOSI_PIN, SD_CS_PIN);
  digitalWrite(SD_CS_PIN, HIGH); // ensure deselected before SD.begin
  pinMode(SD_CS_PIN, OUTPUT);
}

void releaseSD() {
  // deselect card first
  digitalWrite(SD_CS_PIN, HIGH);
  // release lock, RP2040 pull-up will go HIGH
  pinMode(SD_LOCK_PIN, INPUT);
  // Tri-state MOSI/SCK (optional but recommended)
  pinMode(MOSI_PIN, INPUT);
  pinMode(SCK_PIN, INPUT);
}

bool beginSD() {
#if SKIP_SD
  // Pretend SD is available for UI checks
  return true;
#else
  if (sdReady) return true;
  claimSD();
  delay(2);
  if (!SD.begin(SD_CS_PIN, SPI, 40000000)) { // try 40 MHz; lower if unstable
    // fallback slower
    SD.end();
    delay(2);
    if (!SD.begin(SD_CS_PIN, SPI, 10000000)) {
      releaseSD();
      return false;
    }
  }
  sdReady = true;
  return true;
#endif
}

void endSD() {
#if SKIP_SD
  return;
#else
  if (!sdReady) return;
  SD.end();
  sdReady = false;
  releaseSD();
#endif
}



String contentType(const String& filename) {
  if (filename.endsWith(".htm") || filename.endsWith(".html")) return "text/html";
  if (filename.endsWith(".css")) return "text/css";
  if (filename.endsWith(".js")) return "application/javascript";
  if (filename.endsWith(".json")) return "application/json";
  if (filename.endsWith(".png")) return "image/png";
  if (filename.endsWith(".jpg") || filename.endsWith(".jpeg")) return "image/jpeg";
  if (filename.endsWith(".gif")) return "image/gif";
  if (filename.endsWith(".txt")) return "text/plain";
  if (filename.endsWith(".pdf")) return "application/pdf";
  if (filename.endsWith(".zip")) return "application/zip";
  return "application/octet-stream";
}

String htmlHeader(const String& title, bool showReset = true) {
  String header = String(F("<!DOCTYPE html><html><head><meta charset='utf-8'>")) +
                  F("<meta name='viewport' content='width=device-width,initial-scale=1'>") +
                  F("<title>") + title + F("</title>") +
                  F("<style>:root{color-scheme:dark;}body{background:#0b1220;color:#e8ecf4;font-family:system-ui,'Segoe UI',Arial,sans-serif;margin:0;min-height:100vh;display:flex;flex-direction:column;}" )+
                  F("a{color:#8ab4f8;text-decoration:none;word-break:break-word;}a:hover{text-decoration:underline;}" )+
                  F("main{max-width:960px;margin:0 auto;padding:24px;flex:1;width:100%;box-sizing:border-box;}" )+
                  F("header{background:#10192f;border-bottom:1px solid #1f2a3c;box-shadow:0 2px 12px rgba(0,0,0,0.35);}" )+
                  F("header .wrap{max-width:960px;margin:0 auto;display:flex;align-items:center;justify-content:space-between;gap:12px;padding:16px 24px;}" )+
                  F(".right{display:flex;align-items:center;gap:10px;}" )+
                  F(".btn{background:#2563eb;color:#fff;border:none;padding:8px 12px;border-radius:6px;cursor:pointer;font-weight:600;} .btn:hover{background:#1d4ed8;}" )+
                  F(".btn.ghost{background:transparent;color:#e8ecf4;border:1px solid #334155;} .btn.ghost:hover{background:#172036;}" )+
                  F(".btn.danger{border-color:#b91c1c;color:#ffb4b4;} .btn.danger:hover{background:#2a0f10;}" )+
                  F("#logoImg{width:42px;height:42px;display:block;filter:invert(1) grayscale(1) brightness(2);} " )+
                  F("h1{font-size:1.4rem;font-weight:600;margin:0;color:#f1f5ff;}" )+
                  F("footer{border-top:1px solid #1f2a3c;margin-top:40px;padding:16px 24px;background:#10192f;color:#97a5c7;}" )+
                  F("table{border-collapse:collapse;width:100%;margin-top:16px;box-shadow:0 0 0 1px #1f2a3c;}" )+
                  F("th,td{padding:10px;border-bottom:1px solid #1f2a3c;}th{text-align:left;color:#cbd7ff;}tr:hover td{background:#16233a;}" )+
                  F("button{background:#2563eb;color:#fff;border:none;padding:8px 14px;border-radius:6px;cursor:pointer;font-weight:600;}button:hover{background:#1d4ed8;}" )+
                  F("input,select{background:#0f1729;color:#e8ecf4;border:1px solid #1f2a3c;border-radius:6px;padding:8px;}" )+
                  F("form{margin:0;}code{background:#1f2a3c;color:#f8fafc;padding:2px 6px;border-radius:4px;}label{font-weight:600;display:block;margin:12px 0 6px;}" )+
                  F(".notice{border-radius:6px;padding:12px 16px;margin:0 0 20px;border:1px solid transparent;}" )+
                  F(".notice.error{background:#2f1120;border-color:#7f1d1d;color:#fca5a5;}")+
                  F("</style></head><body><header><div class='wrap'>")
                  "<div style='display:flex;align-items:center;gap:12px'>"
                  "<a href='/' title='PS2 SD Server home'><img id='logoImg' src='/logo.png' alt='PS2 logo'></a>"
                  "<h1>PS2 SD Server</h1>"
                  "</div>";

  header += "<div class='right'>";
  if (showReset) {
    header += "<form method='POST' action='/wipe' onsubmit=\\\"return confirm('Are you sure, you want to reset Wifi-Settings');\\\">";
    header += "<button class='btn ghost danger' title='Wi-Fi-SSIDs löschen'>Reset</button>";
    header += "</form>";
  }
  header += "</div>";
  header += "</div></header><main>";
  return header;
};



String htmlFooter() {
  String data = String(F("</main>")) +
    F("<footer><div>PS2 SD Server — http://") + String(MDNS_NAME) + F(".local</div></footer>");
  data += F("</body></html>");
  return data;
}

// --------------- Captive Portal ---------------
void startCaptivePortal() {
  captiveActive = true;
  captiveStatusMessage = "";
  captiveStatusIsError = false;
  // AP + STA to allow scanning while AP is active
  WiFi.mode(WIFI_AP_STA);
  WiFi.softAP(AP_SSID, AP_PASS);
  delay(100);

  // DNS: redirect all domains to AP IP
  dns.start(53, "*", WiFi.softAPIP());

  auto scanToOptions = []() -> String {
    String opts;
    int n = WiFi.scanNetworks(/*async=*/false, /*hidden=*/true);
    for (int i = 0; i < n; ++i) {
      String ssid = WiFi.SSID(i);
      int32_t rssi = WiFi.RSSI(i);
      wifi_auth_mode_t enc = WiFi.encryptionType(i);
      int pct = (int)constrain(2 * (rssi + 100), 0, 100); // rough signal %
      String lock = (enc == WIFI_AUTH_OPEN) ? "🔓" : "🔒"; // 🔓/🔒
      // De-duplicate empty SSIDs
      if (ssid.length() == 0) ssid = String("Hidden Network");
      // Escape HTML entities for value/text
      String esc;
      for (size_t j = 0; j < ssid.length(); ++j) {
        char c = ssid[j];
        if (c == '&') esc += "&amp;";
        else if (c == '<') esc += "&lt;";
        else if (c == '>') esc += "&gt;";
        else if (c == '\"') esc += "&quot;";
        else if (c == '\'') esc += "&#39;";
        else esc += c;
      }
      opts += "<option value=\"" + esc + "\">" + lock + " " + esc + " (" + String(pct) + "%)</option>";
    }
    if (n <= 0) {
      opts += F("<option disabled>No networks found</option>");
    }
    return opts;
  };

  // Minimal portal pages to trigger OS captive detection, now with Wi‑Fi scan
  auto sendPortal = [scanToOptions](){
    String options = scanToOptions();
    String page = htmlHeader("PS2 Setup", false) +
      F("<h2>Wi‑Fi Setup</h2>") +
      (captiveStatusMessage.length() ? (String("<div class='notice") + (captiveStatusIsError ? " error'" : "'") + ">" + captiveStatusMessage + "</div>") : String()) +
      F("<form method='POST' action='/save' onsubmit=\"document.getElementById('ssid').value=document.getElementById('ssidSel').value;\">") +
      F("<label>Network</label><br>") +
      F("<select id='ssidSel' name='ssidSel' style='width:100%'>") + options + F("</select><br><br>") +
      F("<input type='hidden' id='ssid' name='ssid'>") +
      F("<label>Password</label><br><input name='pass' type='password' style='width:100%'><br><br>") +
      F("<button type='submit'>Save & Reboot</button> <a href='/rescan'>Rescan</a>") +
      F("</form>") + htmlFooter();
    server.send(200, "text/html", page);
  };

  server.on("/", HTTP_GET, sendPortal);
  server.on("/index.html", HTTP_GET, sendPortal);
  server.on("/rescan", HTTP_GET, [sendPortal](){
    WiFi.scanDelete();
    sendPortal();
  });

  server.on("/save", HTTP_POST, [sendPortal](){
    String ssid = server.arg("ssid");
    String pass = server.arg("pass");
    if (ssid.isEmpty()) {
      captiveStatusMessage = F("Please select a Wi‑Fi network.");
      captiveStatusIsError = true;
      sendPortal();
      return;
    }

    lastDisconnectReason = WIFI_REASON_UNSPECIFIED;
    lastDisconnectReasonValid = false;
    skipStaDisconnectEvents++;
    WiFi.disconnect(false, false);
    drainSkippedDisconnects();
    WiFi.persistent(false);
    WiFi.begin(ssid.c_str(), pass.c_str());
    wl_status_t status = WiFi.waitForConnectResult(WIFI_CONNECT_TIMEOUT_MS);
    WiFi.persistent(true);

    if (status == WL_CONNECTED) {
      saveCreds(ssid, pass);
      captiveStatusMessage = "";
      captiveStatusIsError = false;
      server.send(200, "text/html", htmlHeader("Saved", false) + F("<p>Saved. Rebooting…</p>") + htmlFooter());
      delay(500);
      ESP.restart();
    } else {
      wifi_err_reason_t reason = lastDisconnectReasonValid ? lastDisconnectReason
                                                           : static_cast<wifi_err_reason_t>(WiFi.reason());
      lastDisconnectReasonValid = false;
      skipStaDisconnectEvents++;
      WiFi.disconnect(true, false);
      drainSkippedDisconnects();
      WiFi.mode(WIFI_AP_STA);
      WiFi.softAP(AP_SSID, AP_PASS);
      if (reason == WIFI_REASON_AUTH_FAIL ||
          reason == WIFI_REASON_MIC_FAILURE ||
          reason == WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT ||
          reason == WIFI_REASON_802_1X_AUTH_FAILED ||
          reason == WIFI_REASON_AUTH_EXPIRE) {
        captiveStatusMessage = F("Incorrect password. Please try again.");
      } else {
        captiveStatusMessage = F("Failed to connect. Please verify the password and try again.");
      }
      captiveStatusIsError = true;
      sendPortal();
    }
  });

  // logo route (serve embedded PNG)
  server.on("/logo.png", HTTP_GET, handleLogo);

  // Known captive endpoints
  server.on("/generate_204", HTTP_GET, sendPortal);                 // Android
  server.on("/gen_204", HTTP_GET, sendPortal);
  server.on("/hotspot-detect.html", HTTP_GET, sendPortal);          // iOS/macOS
  server.on("/library/test/success.html", HTTP_GET, sendPortal);
  server.on("/ncsi.txt", HTTP_GET, sendPortal);                     // Windows
  server.onNotFound([](){
    if (captiveActive) {
      // Redirect everything to portal
      server.sendHeader("Location", String("http://") + WiFi.softAPIP().toString() + "/", true);
      server.send(302, "text/plain", "");
    } else {
      server.send(404, "text/plain", "Not found");
    }
  });

  server.begin();
}

// --------------- File Server ---------------
String listDirHTML(const char* path) {
  String out;
  out += htmlHeader("ps2.local – SD");
  out += F("<h2>SD Browser</h2>");
  out += F("<form action='/upload' method='POST' enctype='multipart/form-data'>"
           "<input type='file' name='upload'> <button>Upload</button></form>");
  out += F("<p><small>Note: SD is shared with RP2040. ESP32 locks SD during operations.</small></p>");
#if SKIP_SD
  // Preview / placeholder when SD is disabled
  out += F("<p><b>SD access disabled (preview mode)</b></p>");
  out += F("<table><tr><th>Name</th><th>Size</th><th>Actions</th></tr>");
  out += "<tr><td><a href='#'>example.txt</a></td><td>1234</td><td>"
         "<form style='display:inline'><button disabled>Rename</button></form> "
         "<form style='display:inline'><button disabled>Delete</button></form></td></tr>";
  out += "<tr><td>[DIR] backup</td><td>—</td><td></td></tr>";
  out += F("</table>");
  out += htmlFooter();
  return out;
#endif

  File dir = SD.open(path);
  if (!dir || !dir.isDirectory()) {
    out += F("<p><b>Cannot open directory.</b></p>");
    out += htmlFooter();
    return out;
  }
  out += F("<table><tr><th>Name</th><th>Size</th><th>Actions</th></tr>");
  File f;
  while ((f = dir.openNextFile())) {
    String name = String(f.name());
    bool isDir = f.isDirectory();
    size_t sz = isDir ? 0 : f.size();
    out += "<tr><td>";
    out += isDir ? ("[DIR] " + name) : ("<a href='/dl?path=" + name + "'>" + name + "</a>");
    out += "</td><td>" + String(sz) + "</td><td>";
    // Rename & Delete (skip root dir)
    if (!isDir) {
      out += "<form style='display:inline' method='POST' action='/rename'>"
             "<input type='hidden' name='old' value='" + name + "'>"
             "<input name='now' placeholder='new name'>"
             "<button>Rename</button></form> ";
      out += "<form style='display:inline' method='POST' action='/delete' onsubmit='return confirm(\"Delete?\")'>"
             "<input type='hidden' name='path' value='" + name + "'>"
             "<button>Delete</button></form>";
    }
    out += "</td></tr>";
    f.close();
  }
  out += F("</table>");
  out += htmlFooter();
  return out;
}

void handleRoot() {
  if (!beginSD()) { server.send(500, "text/plain", "SD init failed"); return; }
  String page = listDirHTML("/");
  endSD();
  server.send(200, "text/html", page);
}

void handleWipe() {
  // Wi-Fi-Creds in NVS löschen
  prefs.begin("wifi", false);
  prefs.remove("ssid");
  prefs.remove("pass");
  prefs.end();

  server.send(200, "text/html",
              htmlHeader("Wi-Fi reset") +
              F("<p>Done!</p>") +
              htmlFooter());
  delay(600);
  ESP.restart();
}

void handleDownload() {
#if SKIP_SD
  server.send(503, "text/plain", "SD disabled (preview mode)");
  return;
#else
  if (!server.hasArg("path")) { server.send(400, "text/plain", "Missing path"); return; }
  String path = server.arg("path");
  if (!beginSD()) { server.send(500, "text/plain", "SD init failed"); return; }
  File f = SD.open(path, FILE_READ);
  if (!f || f.isDirectory()) { endSD(); server.send(404, "text/plain", "Not found"); return; }
  server.streamFile(f, contentType(path));
  f.close();
  endSD();
#endif
}

void handleDelete() {
#if SKIP_SD
  server.send(503, "text/plain", "SD disabled (preview mode)");
  return;
#else
  String path = server.arg("path");
  if (path.isEmpty()) { server.send(400, "text/plain", "Missing path"); return; }
  if (!beginSD()) { server.send(500, "text/plain", "SD init failed"); return; }
  bool ok = SD.remove(path);
  endSD();
  if (!ok) { server.send(500, "text/plain", "Delete failed"); return; }
  server.sendHeader("Location", String("/"), true);
  server.send(303);
#endif
}

void handleRename() {
#if SKIP_SD
  server.send(503, "text/plain", "SD disabled (preview mode)");
  return;
#else
  String oldn = server.arg("old");
  String now = server.arg("now");
  if (oldn.isEmpty() || now.isEmpty()) { server.send(400, "text/plain", "Missing names"); return; }
  if (!beginSD()) { server.send(500, "text/plain", "SD init failed"); return; }
  bool ok = SD.rename(oldn, now);
  endSD();
  if (!ok) { server.send(500, "text/plain", "Rename failed"); return; }
  server.sendHeader("Location", String("/"), true);
  server.send(303);
#endif
}

// Upload handler (multipart)
File uploadFile;
size_t uploadedBytes = 0;

void handleUpload() {
#if SKIP_SD
  // Preview mode: accept upload stream but don't touch filesystem
  HTTPUpload& up = server.upload();
  if (up.status == UPLOAD_FILE_START) {
    uploadedBytes = 0;
  } else if (up.status == UPLOAD_FILE_WRITE) {
    uploadedBytes += up.currentSize;
    if (uploadedBytes > MAX_UPLOAD_BYTES) {
      // Too large: stop
      server.send(413, "text/plain", "Upload too large");
      return;
    }
  } else if (up.status == UPLOAD_FILE_END) {
    // Inform client that uploads are disabled in preview
    server.send(503, "text/plain", "SD disabled (preview mode)");
  }
  return;
#else
  HTTPUpload& up = server.upload();
  if (up.status == UPLOAD_FILE_START) {
    uploadedBytes = 0;
    if (!beginSD()) { server.send(500, "text/plain", "SD init failed"); return; }
    String filename = String("/") + up.filename;
    if (SD.exists(filename)) SD.remove(filename);
    uploadFile = SD.open(filename, FILE_WRITE);
    if (!uploadFile) { endSD(); server.send(500, "text/plain", "Open failed"); return; }
  } else if (up.status == UPLOAD_FILE_WRITE) {
    uploadedBytes += up.currentSize;
    if (uploadedBytes > MAX_UPLOAD_BYTES) {
      if (uploadFile) uploadFile.close();
      SD.remove( String("/") + server.upload().filename );
      endSD();
      server.send(413, "text/plain", "Upload too large");
      return;
    }
    if (uploadFile) uploadFile.write(up.buf, up.currentSize);
  } else if (up.status == UPLOAD_FILE_END) {
    if (uploadFile) uploadFile.close();
    endSD();
    server.sendHeader("Location", String("/"), true);
    server.send(303);
  }
  return;
#endif
}

// --------------- Wi‑Fi / mDNS ---------------
void startFileServer() {
  // switch out of captive mode and register file server routes
  captiveActive = false;

  // stop DNS captive server if it was running
  dns.stop();

  // Register routes for file browsing/actions
  server.on("/", HTTP_GET, handleRoot);
  server.on("/index.html", HTTP_GET, handleRoot);
  server.on("/dl", HTTP_GET, handleDownload);
  server.on("/delete", HTTP_POST, handleDelete);
  server.on("/rename", HTTP_POST, handleRename);
  server.on("/logo.png", HTTP_GET, handleLogo);
  server.on("/wipe", HTTP_POST, handleWipe);
  // Upload: final handler (called after upload) is empty because handleUpload sends responses itself;
  // the upload handler processes the multipart stream.
  server.on("/upload", HTTP_POST, [](){}, handleUpload);

  // Not-found: when not in captive mode return 404, otherwise redirect to portal
  server.onNotFound([](){
    if (!captiveActive) {
      server.send(404, "text/plain", "Not found");
    } else {
      server.sendHeader("Location", String("http://") + WiFi.softAPIP().toString() + "/", true);
      server.send(302, "text/plain", "");
    }
  });

  server.begin();
}

void connectOrCaptive() {
  WifiCreds c = loadCreds();
  if (c.ssid.length() == 0) {
    startCaptivePortal();
    return;
  }

  WiFi.mode(WIFI_STA);
  WiFi.begin(c.ssid.c_str(), c.pass.c_str());

  uint32_t start = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - start < WIFI_CONNECT_TIMEOUT_MS) {
    delay(200);
  }
  if (WiFi.status() != WL_CONNECTED) {
    // Fallback to captive AP
    startCaptivePortal();
    return;
  }

  // Connected
  if (MDNS.begin(MDNS_NAME)) {
    MDNS.addService("http", "tcp", 80);
  }
  startFileServer();
}

// Wi‑Fi event handler for auto AP fallback
void onWifiEvent(WiFiEvent_t event, WiFiEventInfo_t info) {
  switch (event) {
#if defined(ARDUINO_EVENT_WIFI_STA_DISCONNECTED) || defined(SYSTEM_EVENT_STA_DISCONNECTED)
  #if defined(ARDUINO_EVENT_WIFI_STA_DISCONNECTED)
    case ARDUINO_EVENT_WIFI_STA_DISCONNECTED:
  #else
    case SYSTEM_EVENT_STA_DISCONNECTED:
  #endif
      if (skipStaDisconnectEvents > 0) {
        skipStaDisconnectEvents--;
        break;
      }
      lastDisconnectReason = static_cast<wifi_err_reason_t>(info.wifi_sta_disconnected.reason);
      lastDisconnectReasonValid = true;
      // If we were serving, fallback to AP with captive portal
      if (!captiveActive) {
        server.stop();
        startCaptivePortal();
      }
      break;
#endif
    default: break;
  }
}

// ----------------- Setup/Loop -----------------
void setup() {
  pinMode(SD_LOCK_PIN, INPUT); // released by default
  pinMode(SD_CS_PIN, OUTPUT); digitalWrite(SD_CS_PIN, HIGH);
  pinMode(MOSI_PIN, INPUT); pinMode(SCK_PIN, INPUT); pinMode(MISO_PIN, INPUT);

  WiFi.onEvent(onWifiEvent);
  connectOrCaptive();
  
}

void loop() {
  // Handle servers
  server.handleClient();
  if (captiveActive) dns.processNextRequest();
}



/*
  ===== Notes =====
  1) If SD access is flaky at 40 MHz, reduce SPI speed in SD.begin(..., 10000000).
  2) Ensure the RP2040 truly tri-states its SPI pins when SD_LOCK_PIN is released, to avoid bus contention.
  3) For security, consider setting an AP password during setup, and add simple Basic Auth to file actions.
  4) You can expose a JSON API for automation by returning JSON in list/rename/delete handlers.
  5) To change hostname: set MDNS_NAME above; users reach http://ps2.local.
*/
