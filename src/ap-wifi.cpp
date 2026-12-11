#include "ap-wifi.h"
#include <ESP8266WiFi.h>
#include <ESP8266mDNS.h>
#include <DNSServer.h>
#include <ESP8266WebServer.h>
#include "main.h"

bool          WIFI_STATUS = false;                 // global variable for wifi status
bool          AP_STATUS = false;            // global variable for access point mode status
static bool   portalStopRequested = false;  // set by /stopap, handled by handlePortal()


// FS AND EEPROM LIBRARIES
// ----------------------------------------------------
#include <EEPROM.h>
#include <string.h>
#include <LittleFS.h>

// Structure for data saved in EEPROM
settings userdata = {};


extern void resetFlag(int i); // Explicit declaration



//
// WEMOS FUNCTION, WIFI
// AP, PORTAL, EPROM...
// ----------------------------------------------------

DNSServer dnsServer;
ESP8266WebServer webServer(80);

String projectName() {
    uint32_t chipId = ESP.getChipId();
    char projectname[50];
    sprintf(projectname, "ledmatrix_%X", chipId);
    return String(projectname);
}

// FS AND EEPROM FUNCTIONS
// -----------------------------------------------------

// Set every field to its default value (WiFi not configured)
static void setDefaultUserData() {
  memset(&userdata, 0, sizeof(userdata));
  userdata.magic = SETTINGS_MAGIC;
  userdata.version = SETTINGS_VERSION;
  strlcpy(userdata.text, DEFAULT_TEXT, sizeof(userdata.text));
  userdata.effect[0] = DEFAULT_EFFECT;
  strlcpy(userdata.brightness, DEFAULT_BRIGHTNESS, sizeof(userdata.brightness));
  strlcpy(userdata.color, DEFAULT_COLOR, sizeof(userdata.color));
  userdata.check[0] = '0';  // wifi not configured
  userdata.check[1] = '1';  // settings valid: the effect is shown right away
}

// true if s is in #RRGGBB format
static bool isValidColor(const char *s) {
  if (s[0] != '#' || strlen(s) != 7) return false;
  for (int i = 1; i < 7; i++) {
    if (!isxdigit((unsigned char)s[i])) return false;
  }
  return true;
}

// Fix fields read from EEPROM: terminators, effect, brightness, color, flags
// Cut a trailing incomplete UTF-8 sequence (strlcpy can split a multi-byte
// character when the text is longer than the buffer)
static void utf8TrimIncomplete(char *s) {
  size_t len = strlen(s);
  if (len == 0) return;
  size_t i = len - 1;
  while (i > 0 && ((uint8_t)s[i] & 0xC0) == 0x80) i--;  // find the lead byte
  uint8_t lead = (uint8_t)s[i];
  size_t need = lead < 0x80 ? 1 : (lead & 0xE0) == 0xC0 ? 2 : (lead & 0xF0) == 0xE0 ? 3 : (lead & 0xF8) == 0xF0 ? 4 : 1;
  if (i + need > len) s[i] = '\0';
}

static void sanitizeUserData() {
  // every string must be terminated inside its own buffer
  userdata.ssid[sizeof(userdata.ssid) - 1] = '\0';
  userdata.password[sizeof(userdata.password) - 1] = '\0';
  userdata.text[sizeof(userdata.text) - 1] = '\0';
  userdata.effect[sizeof(userdata.effect) - 1] = '\0';
  userdata.brightness[sizeof(userdata.brightness) - 1] = '\0';
  userdata.color[sizeof(userdata.color) - 1] = '\0';
  userdata.check[sizeof(userdata.check) - 1] = '\0';
  utf8TrimIncomplete(userdata.text);

  if (userdata.effect[0] == '\0' || strchr(VALID_EFFECTS, userdata.effect[0]) == NULL) {
    userdata.effect[0] = DEFAULT_EFFECT;
  }

  int b = atoi(userdata.brightness);
  if (b < 1 || b > 255) {
    strlcpy(userdata.brightness, DEFAULT_BRIGHTNESS, sizeof(userdata.brightness));
  }

  if (!isValidColor(userdata.color)) {
    strlcpy(userdata.color, DEFAULT_COLOR, sizeof(userdata.color));
  }

  if (userdata.check[0] != '1') userdata.check[0] = '0';
  userdata.check[1] = '1';  // after sanitizing, settings are always usable
}

// Validate data and save it to EEPROM (magic and version included)
static void saveUserData() {
  userdata.magic = SETTINGS_MAGIC;
  userdata.version = SETTINGS_VERSION;
  sanitizeUserData();
  EEPROM.put(0, userdata);
  EEPROM.commit();
  Serial.println("EEPROM: settings saved");
}

// Read user data from EEPROM (wifi pass...)
// If EEPROM is empty, from another version or corrupted, defaults are used.
// Writes nothing: data is saved only from the portal.
void readUserData(){
  EEPROM.begin(sizeof(struct settings) );
  EEPROM.get( 0, userdata );

  if (userdata.magic != SETTINGS_MAGIC || userdata.version != SETTINGS_VERSION) {
    Serial.println("EEPROM: no data or different version, using defaults");
    setDefaultUserData();
  } else {
    sanitizeUserData();
  }
}





// WIFI FUNCTIONS
// -----------------------------------------------------


// Escape a value before putting it into an HTML page.
// < > & " ' would break the page (e.g. text with " inside value="#text#"),
// # is escaped so a value containing a placeholder (e.g. "#effect#")
// is not replaced again by the following replacements.
static String htmlEscape(const String &in) {
    String out;
    out.reserve(in.length() + 16);
    for (size_t i = 0; i < in.length(); i++) {
        char c = in[i];
        switch (c) {
            case '&':  out += F("&amp;");  break;
            case '<':  out += F("&lt;");   break;
            case '>':  out += F("&gt;");   break;
            case '"':  out += F("&quot;"); break;
            case '\'': out += F("&#39;");  break;
            case '#':  out += F("&#35;");  break;
            default:   out += c;
        }
    }
    return out;
}

// Serve a file from LittleFS. Each keys[i] placeholder is replaced with
// values[i], HTML-escaped.
void handleFile(String path, String keys[], String values[], size_t numReplacements) {
    File file = LittleFS.open(path, "r");
    if (!file) {
        Serial.print("File not found: ");
        Serial.println(path);
        webServer.send(404, "text/plain", "404: File Not Found");
        return;
    }

    Serial.printf("Serving %s, size: %d bytes\n", path.c_str(), file.size());

    // Pick the content type
    const char *contentType = "text/plain";
    if (path.endsWith(".css")) {
        contentType = "text/css";
    } else if (path.endsWith(".js")) {
        contentType = "application/javascript";
    } else if (path.endsWith(".html")) {
        contentType = "text/html";
    }

    // Always answer through the web server API (streamFile / send): it writes
    // the status line and headers. Writing to client() directly sent the body
    // without them and left queued headers for the next response.

    if (numReplacements == 0) {
        // static file: streamed in chunks, never loaded whole in RAM
        webServer.streamFile(file, contentType);
        file.close();
        return;
    }

    // template: load, replace placeholders, send a complete response
    String content = file.readString();
    file.close();

    for (size_t i = 0; i < numReplacements; i++) {
        content.replace(keys[i], htmlEscape(values[i]));
    }

    webServer.send(200, contentType, content);
}


// AP PORTAL: homepage, load home.html from FS
void handleHomeMenu() {
    handleFile("/home.html", {}, {}, 0);
}

// AP PORTAL: handle css
void handleCSS() {
  handleFile("/style.css", {}, {}, 0);
}

// AP PORTAL: form that shows SSID/password fields (also POST variables)
void handleFormWifiSetup() {

  if (webServer.method() == HTTP_POST) {

    // strlcpy always truncates and terminates: no overflow even if the client
    // sends more characters than the HTML maxlength
    strlcpy(userdata.ssid,     webServer.arg("ssid").c_str(),     sizeof(userdata.ssid));
    strlcpy(userdata.password, webServer.arg("password").c_str(), sizeof(userdata.password));
    userdata.check[0] = userdata.ssid[0] != '\0' ? '1' : '0';  // configured only if there is an SSID

    saveUserData();

    handleFile("/savedsettings.html", {}, {}, 0);
      
  } else {

    String keys[] = {"#ssid#", "#pwd#"};
    String s = userdata.ssid;
    String p = userdata.password;
    String values[] = {
        userdata.check[0] != '1' ? "" : s,
        userdata.check[0] != '1' ? "" : p
    };

    handleFile("/wifisetup.html", keys, values, 2);

  }
  
}

// AP PORTAL: another form for more settings (meteo url...) (TO DO)
void handleFormSettings() {


  if (webServer.method() == HTTP_POST) {

    strlcpy(userdata.text, webServer.arg("text").c_str(), sizeof(userdata.text));
    strlcpy(userdata.effect, webServer.arg("effect").c_str(), sizeof(userdata.effect));
    strlcpy(userdata.color, webServer.arg("color").c_str(), sizeof(userdata.color));

    // brightness is validated as a number before copying:
    // a long value (e.g. "1000") would be truncated to a valid but wrong number
    long b = webServer.arg("brightness").toInt();
    if (b >= 1 && b <= 255) {
      snprintf(userdata.brightness, sizeof(userdata.brightness), "%ld", b);
    } else {
      strlcpy(userdata.brightness, DEFAULT_BRIGHTNESS, sizeof(userdata.brightness));
    }

    // effect, color, terminators and flags are fixed by sanitizeUserData()
    saveUserData();

    handleFile("/savedsettings.html", {}, {}, 0);
    resetFlag( 5 );
    
  } else {
    String keys[] = {"#text#", "#effect#", "#brightness#", "#color#"};
    String values[] = {
        userdata.check[1] != '1' ? "" : userdata.text,
        userdata.check[1] != '1' ? "" : userdata.effect,
        userdata.check[1] != '1' ? "" : userdata.brightness,
        userdata.check[1] != '1' ? "" : userdata.color
    };
    handleFile("/settings.html", keys, values, 4);
    
  }
  
}


// Try wi-fi connection for "sec" seconds, return true on success
boolean tryWifi(int sec) {
    // comparison with string literal results in unspecified behavior
    if(userdata.check[0] != '1' || strcmp(userdata.ssid, "") == 0 ) {
        Serial.println("wifi not configured");
        return false;
    }

  WiFi.mode(WIFI_STA);
  Serial.println("Try wifi");
  Serial.println(userdata.ssid);
  WiFi.begin(userdata.ssid, userdata.password);

  byte tries = 0;
  byte onOffLed = 0;
  while (WiFi.status() != WL_CONNECTED) {
    onOffLed++;
    Serial.print(".");
    if(onOffLed % 2==1) digitalWrite(LED_BUILTIN, LOW); else digitalWrite(LED_BUILTIN, HIGH);
    delay(1000);
    if (tries++ > sec) {
      // fail to connect
      digitalWrite(LED_BUILTIN, HIGH);
      Serial.println("");
      return false;
    }
  }
  Serial.println("");
  digitalWrite(LED_BUILTIN, HIGH);
  return true; 
}

// Connect to wifi, tries multiple "times", if fail and startSetupPortal is true launch AP portal
void connectToWifi(int times, bool startSetupPortal) {
  int i =0;
  while(i<times && WIFI_STATUS==false) {
    WIFI_STATUS = tryWifi(10);
    i++;
  }
  if(!WIFI_STATUS) {
    if(startSetupPortal) startPortal();
    Serial.println("WIFI not found");
  } else {
    Serial.println("WIFI OK");
    
    if (MDNS.begin( projectName() )) {
      Serial.println("MDNS responder started");
    }

  }

}

// AP PORTAL: handle stop AP url
void handleStopAP(){
  
    String keys[] = {"#title#", "#msg#"};
    String values[] = {
        "Stop AP",
        "Access point stopped."
    };
    handleFile("/generic.html", keys,values, 2);
    // the portal cannot be stopped from inside one of its own handlers:
    // handlePortal() does it after handleClient() returns
    portalStopRequested = true;
}

// AP PORTAL: register web server routes (first time only)
static void registerPortalRoutes() {
  static bool registered = false;
  if (registered) return;
  registered = true;

  // replay to all requests with same HTML
  webServer.onNotFound([]() {

    webServer.send(200, "text/html", "<HTML><HEAD><meta http-equiv='refresh' content='3; url=/'></HEAD><BODY>Captive Portal<script>location.href='/';</script></BODY></HTML>");
    
      
  });
  webServer.on("/generate_204", []() {  // Android captive portal
    // webServer.sendHeader("Location", "/", true); // Redirect to the captive portal home
    // webServer.send(302, "text/plain", ""); // HTTP 302: Found

    webServer.send(204, "text/html", "<HTML><HEAD><meta http-equiv='refresh' content='3; url=/'></HEAD><BODY>Captive Portal<script>location.href='/';</script></BODY></HTML>");

  });
  webServer.on("/hotspot-detect.html", []() {  // Apple captive portal
      webServer.send(200, "text/html", "<HTML><HEAD><meta http-equiv='refresh' content='3; url=/'></HEAD><BODY>Captive Portal<script>location.href='/';</script></BODY></HTML>");
  });
  webServer.on("/ncsi.txt", []() {  // Windows captive portal
      webServer.sendHeader("Location", "/", true); // Redirect to the captive portal home
      webServer.send(302, "text/plain", ""); // HTTP 302: Found
  });

  webServer.on("/",  handleHomeMenu);           // HOME
  webServer.on("/style.css",  handleCSS);       // CSS
  webServer.on("/wifisetup",  handleFormWifiSetup);   // WIFI SETTINGS
  webServer.on("/settings", handleFormSettings ); // LED STRIP SETTINGS
  webServer.on("/stopap",  handleStopAP);             // STOP AP
}

// AP PORTAL: start access point, DNS and web server, then return immediately.
// The portal is served by handlePortal(), called from loop(), so the display
// keeps running while the portal is open.
void startPortal() {
  if (AP_STATUS) return;

  Serial.println("");
  Serial.println("Start access point");
  AP_STATUS = true;

  // http://192.168.4.1
  IPAddress apIP(192, 168, 4, 1);

  Serial.println(projectName());
  
  WiFi.mode(WIFI_AP);
  WiFi.softAPConfig(apIP, apIP, IPAddress(255, 255, 255, 0));
  WiFi.softAP( projectName() );

  // routes are registered only once: calling webServer.on()
  // on every portal start piled up duplicate handlers and used heap
  registerPortalRoutes();
  
  // if DNSServer is started with "*" for domain name, it will reply with
  // provided IP to all DNS request
  dnsServer.start(53, "*", apIP);
  
  portalStopRequested = false;
  webServer.begin();
  Serial.println("WEB SERVER STARTED");
}

// AP PORTAL: stop web server, DNS and access point
static void stopPortal() {
  // stop web server and DNS so they restart cleanly next time
  webServer.stop();
  dnsServer.stop();
  WiFi.softAPdisconnect(true);
  AP_STATUS = false;
  portalStopRequested = false;
  Serial.println("WEB SERVER STOPPED");
  connectToWifi();
}

// AP PORTAL: ask to close the portal (e.g. from the button).
// The stop happens in handlePortal(), outside any request handler.
void requestPortalStop() {
  if (AP_STATUS) portalStopRequested = true;
}

// AP PORTAL: serve pending DNS/HTTP requests. Non-blocking, call it from loop()
void handlePortal() {
  if (!AP_STATUS) return;
  dnsServer.processNextRequest();
  webServer.handleClient();
  if (portalStopRequested) stopPortal();
}
