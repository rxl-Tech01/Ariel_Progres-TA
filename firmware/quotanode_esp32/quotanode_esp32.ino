#include <Arduino.h>
#include <ctype.h>

// ============================================================================
// 1. KONFIGURASI HARDWARE & MODE FIRMWARE
// ============================================================================
#define MODEM_RX 25
#define MODEM_TX 26
HardwareSerial modem(1);

// Ubah ke 0 untuk NORMAL MODE (sinyal 5 menit, operator saat init/ubah, USSD 1 jam)
#define FIRMWARE_MODE_DEV 1

// ponytail: URL Cloudflare quick-tunnel hardcoded; perbarui jika tunnel restart.
const char* API_URL = "https://abroad-flavor-antenna-modules.trycloudflare.com/api/data";
const char* DEVICE_ID = "NODE-001";

// Urutan menu USSD by.U sementara (ubah jika hasil uji menu kuota berbeda)
const char* USSD_STEPS[] = {"*888#", "12", "1"};
const size_t USSD_STEP_COUNT = sizeof(USSD_STEPS) / sizeof(USSD_STEPS[0]);

// Interval pembacaan (millis, non-blocking)
const unsigned long HEARTBEAT_INTERVAL_MS = 30000UL;
#if FIRMWARE_MODE_DEV
const unsigned long SIGNAL_INTERVAL_MS = 30000UL;
const unsigned long OPERATOR_INTERVAL_MS = 30000UL;
const unsigned long USSD_INTERVAL_MS = 1800000UL;    // 30 menit
#else
const unsigned long SIGNAL_INTERVAL_MS = 300000UL;   // 5 menit
const unsigned long OPERATOR_INTERVAL_MS = 0UL;      // Saat init / perubahan jaringan
const unsigned long USSD_INTERVAL_MS = 7200000UL;    // 2 jam
#endif

// Timeout AT Command & batas sesi USSD
const unsigned long AT_TIMEOUT_MS = 2000UL;
const unsigned long HTTP_INIT_TIMEOUT_MS = 5000UL;
const unsigned long HTTP_ACTION_TIMEOUT_MS = 35000UL;
const unsigned long HTTP_READ_TIMEOUT_MS = 3000UL;
const unsigned long USSD_AT_OK_TIMEOUT_MS = 3000UL;
const unsigned long USSD_STEP_TIMEOUT_MS = 10000UL;
const unsigned long USSD_SESSION_MAX_MS = 20000UL;
const unsigned long USSD_CANCEL_SETTLE_MS = 400UL;
const size_t MAX_MODEM_RESP_LEN = 1536;

// ============================================================================
// 2. STATE GLOBAL TELEMETRI, JADWAL & USSD STATE MACHINE
// ============================================================================
enum UssdState {
  USSD_IDLE,
  USSD_WAIT_CANCEL_SETTLE,
  USSD_WAIT_AT_OK,
  USSD_WAIT_URC
};

bool modemReady = false;
bool firstCyclePending = true;
bool firstSignalPending = true;
bool firstOperatorPending = true;
bool firstUssdPending = true;
bool lastNetRegistered = false;

unsigned long lastHeartbeatMs = 0;
unsigned long lastSignalMs = 0;
unsigned long lastOperatorMs = 0;
unsigned long lastUssdMs = 0;

String currentOperator = "";
bool simVerifiedByU = false;
String verifiedByUSimId = "";
String lastKnownSimId = "";
int currentSignal = -1;       // 0..31 valid, -1 tidak diketahui (termasuk CSQ 99)
bool hasValidSignal = false;

// Status USSD untuk dikirim pada heartbeat berikutnya
String pendingQuotaStatus = "unknown";  // "unknown", "success", "failed"
float pendingQuotaGb = 0.0f;
bool hasPendingQuotaValue = false;
String pendingExpiredDate = "";
uint32_t quotaGeneration = 0;

// State machine USSD non-blocking
UssdState ussdState = USSD_IDLE;
bool ussdSessionDirty = false;
size_t ussdStepIndex = 0;
unsigned long ussdSessionStartMs = 0;
unsigned long ussdStepStartMs = 0;
unsigned long ussdCancelStartMs = 0;
int ussdOkEndPos = -1;
String ussdResp;
String ussdFinalMessage;
String idleUrcLine;
int ussdLastStatus = -1;

// ============================================================================
// 3. UTILITAS UART, STRING & AT COMMAND
// ============================================================================
String formatDebugEscaped(const String& raw) {
  String out;
  out.reserve(raw.length() + 32);
  for (size_t i = 0; i < raw.length(); ++i) {
    uint8_t b = static_cast<uint8_t>(raw[i]);
    if (b == '\r') {
      out += "\\r";
    } else if (b == '\n') {
      out += "\\n";
    } else if (b >= 0x20 && b <= 0x7E) {
      out += static_cast<char>(b);
    } else {
      char hexBuf[8];
      snprintf(hexBuf, sizeof(hexBuf), "[0x%02X]", b);
      out += hexBuf;
    }
  }
  return out;
}

void pollIdleModemUrc() {
  while (modem.available()) {
    char c = static_cast<char>(modem.read());
    if (c == '\n' || idleUrcLine.length() >= 220) {
      String line = idleUrcLine;
      line.replace("\r", "");
      line.trim();
      if (line.length() > 0) {
        Serial.print("[MODEM][URC] ");
        Serial.println(formatDebugEscaped(line));
      }
      idleUrcLine = "";
    } else if (c != '\r') {
      idleUrcLine += c;
    }
  }
}

void drainModemInput() {
  if (idleUrcLine.length() > 0) {
    String line = idleUrcLine;
    line.trim();
    if (line.length() > 0) {
      Serial.print("[MODEM][URC] ");
      Serial.println(formatDebugEscaped(line));
    }
    idleUrcLine = "";
  }
  while (modem.available()) {
    modem.read();
  }
}

bool isDigitsOnly(const String& s) {
  if (s.length() == 0) return false;
  for (size_t i = 0; i < s.length(); ++i) {
    if (!isdigit(static_cast<unsigned char>(s[i]))) return false;
  }
  return true;
}

bool hasCompleteLineAfter(const String& buf, int pos) {
  return pos >= 0 && buf.indexOf('\n', pos) >= 0;
}

int findExactLineEnd(const String& buf, const char* target, int fromPos = 0) {
  size_t targetLen = strlen(target);
  int pos = fromPos;
  while (pos <= static_cast<int>(buf.length())) {
    int nl = buf.indexOf('\n', pos);
    int end = (nl >= 0) ? nl : buf.length();
    int trimmedEnd = end;
    while (trimmedEnd > pos && (buf[trimmedEnd - 1] == '\r' || buf[trimmedEnd - 1] == ' ')) {
      --trimmedEnd;
    }
    int trimmedStart = pos;
    while (trimmedStart < trimmedEnd && buf[trimmedStart] == ' ') {
      ++trimmedStart;
    }
    if (static_cast<size_t>(trimmedEnd - trimmedStart) == targetLen &&
        strncmp(buf.c_str() + trimmedStart, target, targetLen) == 0) {
      return (nl >= 0) ? (nl + 1) : end;
    }
    if (nl < 0) break;
    pos = nl + 1;
  }
  return -1;
}

bool hasModemError(const String& buf) {
  return buf.indexOf("\nERROR") >= 0 ||
         buf.indexOf("\rERROR") >= 0 ||
         buf.startsWith("ERROR") ||
         buf.indexOf("+CME ERROR:") >= 0 ||
         buf.indexOf("+CMS ERROR:") >= 0;
}

bool waitModemToken(const char* token, String& response, unsigned long timeoutMs,
                    bool stopOnError = true, bool waitLineEnd = false) {
  unsigned long start = millis();
  bool matchExactOk = (strcmp(token, "OK") == 0);
  while (millis() - start < timeoutMs) {
    while (modem.available()) {
      char c = static_cast<char>(modem.read());
      if (response.length() < MAX_MODEM_RESP_LEN) {
        response += c;
      }
    }

    if (matchExactOk) {
      if (findExactLineEnd(response, "OK") >= 0) {
        return true;
      }
    } else {
      int tokenPos = response.indexOf(token);
      if (tokenPos >= 0) {
        if (!waitLineEnd || hasCompleteLineAfter(response, tokenPos)) {
          return true;
        }
      }
    }

    if (stopOnError && hasModemError(response)) {
      return false;
    }
    yield();
  }
  return false;
}

bool sendATCommand(const char* cmd, const char* expected, unsigned long timeoutMs,
                   String& response, bool stopOnError = true) {
  response = "";
  response.reserve(256);
  drainModemInput();
  modem.println(cmd);
  return waitModemToken(expected, response, timeoutMs, stopOnError, false);
}

// ============================================================================
// 4. INISIALISASI MODEM & CEK JARINGAN
// ============================================================================
bool ensureModemReady(int maxAttempts = 2) {
  Serial.println("[MODEM] Initializing...");
  String resp;
  resp.reserve(256);
  for (int attempt = 1; attempt <= maxAttempts; ++attempt) {
    if (sendATCommand("AT", "OK", 1500UL, resp)) {
      sendATCommand("ATE0", "OK", 1500UL, resp);
      sendATCommand("AT+COPS=3,0", "OK", 1500UL, resp, false);
      Serial.println("[MODEM] Ready");
      return true;
    }
    if (attempt < maxAttempts) {
      unsigned long waitStart = millis();
      while (millis() - waitStart < 500UL) {
        yield();
      }
    }
  }
  Serial.println("[MODEM] Not responding");
  return false;
}

int parseNetworkRegStat(const String& resp, const char* prefix) {
  int idx = resp.indexOf(prefix);
  if (idx < 0) return -1;

  int lineEnd = resp.indexOf('\n', idx);
  String line = (lineEnd >= 0) ? resp.substring(idx, lineEnd) : resp.substring(idx);
  int colon = line.indexOf(':');
  if (colon < 0) return -1;

  String fields = line.substring(colon + 1);
  int comma1 = fields.indexOf(',');
  String statStr;
  if (comma1 >= 0) {
    int comma2 = fields.indexOf(',', comma1 + 1);
    statStr = (comma2 >= 0) ? fields.substring(comma1 + 1, comma2) : fields.substring(comma1 + 1);
  } else {
    statStr = fields;
  }
  statStr.trim();
  if (!isDigitsOnly(statStr)) return -1;
  return statStr.toInt();
}

// Cek apakah modem sudah terdaftar di jaringan seluler (CS / EPS)
bool checkNetworkRegistered() {
  String resp;
  resp.reserve(256);
  bool gotCereg = sendATCommand("AT+CEREG?", "OK", AT_TIMEOUT_MS, resp);
  if (gotCereg) {
    int stat = parseNetworkRegStat(resp, "+CEREG:");
    if (stat == 1 || stat == 5) {
      return true;
    }
  } else if (!hasModemError(resp) && resp.length() == 0) {
    // Modem tidak merespons UART; hindari blocking berantai ke perintah berikutnya
    return false;
  }

  if (sendATCommand("AT+CREG?", "OK", AT_TIMEOUT_MS, resp)) {
    int stat = parseNetworkRegStat(resp, "+CREG:");
    if (stat == 1 || stat == 5) {
      return true;
    }
  }
  return false;
}

// ============================================================================
// 5. PEMBACAAN OPERATOR & SINYAL (AT+COPS?, AT+CSPN?, AT+CIMI, AT+CSQ)
// ============================================================================
String extractQuotedText(const String& line) {
  int q1 = line.indexOf('"');
  int q2 = (q1 >= 0) ? line.indexOf('"', q1 + 1) : -1;
  if (q1 >= 0 && q2 > q1) {
    String out = line.substring(q1 + 1, q2);
    out.trim();
    return out;
  }
  return "";
}

bool containsIgnoreCase(const String& text, const char* needle) {
  String lower = text;
  lower.toLowerCase();
  String target = needle;
  target.toLowerCase();
  return lower.indexOf(target) >= 0;
}

bool isByuBrandText(const String& text) {
  if (containsIgnoreCase(text, "by.u")) return true;
  String lower = text;
  lower.toLowerCase();
  int pos = 0;
  while ((pos = lower.indexOf("byu", pos)) >= 0) {
    bool leftOk = (pos == 0) || !isalnum(static_cast<unsigned char>(lower[pos - 1]));
    int endPos = pos + 3;
    bool rightOk = (endPos >= static_cast<int>(lower.length())) ||
                   !isalnum(static_cast<unsigned char>(lower[endPos]));
    if (leftOk && rightOk) return true;
    pos += 3;
  }
  return false;
}

String readSimImsi() {
  String resp;
  resp.reserve(128);
  if (!sendATCommand("AT+CIMI", "OK", AT_TIMEOUT_MS, resp)) {
    return "";
  }
  int pos = 0;
  while (pos < static_cast<int>(resp.length())) {
    int nl = resp.indexOf('\n', pos);
    String line = (nl >= 0) ? resp.substring(pos, nl) : resp.substring(pos);
    line.trim();
    if (isDigitsOnly(line) && line.length() >= 10 && line.length() <= 16) {
      return line;
    }
    if (nl < 0) break;
    pos = nl + 1;
  }
  return "";
}

void resetByuVerification() {
  simVerifiedByU = false;
  verifiedByUSimId = "";
}

void readOperatorInfo() {
  String resp;
  resp.reserve(256);
  String copsOper = "";
  String simSpn = "";

  String simId = readSimImsi();
  if (simId.length() > 0) {
    if (lastKnownSimId.length() > 0 && simId != lastKnownSimId) {
      Serial.println("[OPERATOR] SIM changed detected, clearing cached SIM identity");
      resetByuVerification();
      currentOperator = "";
    } else if (verifiedByUSimId.length() > 0 && simId != verifiedByUSimId) {
      Serial.println("[OPERATOR] SIM IMSI mismatch, clearing cached by.U verification");
      resetByuVerification();
      currentOperator = "";
    }
    lastKnownSimId = simId;
  }

  // Pastikan format nama operator panjang (alphanumeric), bukan numerik 51010 bila tersedia
  sendATCommand("AT+COPS=3,0", "OK", AT_TIMEOUT_MS, resp, false);

  bool copsOk = sendATCommand("AT+COPS?", "OK", AT_TIMEOUT_MS, resp);
  if (copsOk) {
    int idx = resp.indexOf("+COPS:");
    if (idx >= 0) {
      int end = resp.indexOf('\n', idx);
      String line = (end >= 0) ? resp.substring(idx, end) : resp.substring(idx);
      copsOper = extractQuotedText(line);
    }
  } else if (!hasModemError(resp) && resp.length() == 0) {
    Serial.println("[OPERATOR] AT+COPS? timeout, skipping further operator queries");
    return;
  }

  // AT+CSPN? membaca Service Provider Name dari kartu SIM (untuk konfirmasi by.U)
  if (sendATCommand("AT+CSPN?", "OK", AT_TIMEOUT_MS, resp)) {
    int idx = resp.indexOf("+CSPN:");
    if (idx >= 0) {
      int end = resp.indexOf('\n', idx);
      String line = (end >= 0) ? resp.substring(idx, end) : resp.substring(idx);
      simSpn = extractQuotedText(line);
    }
  }

  bool isTelkomselHost = (copsOper == "51010") || containsIgnoreCase(copsOper, "telkomsel");
  bool spnConfirmsNonByU = (simSpn.length() > 0) && !isByuBrandText(simSpn);
  bool copsConfirmsOtherNet = (copsOper.length() > 0) && !isTelkomselHost && !isByuBrandText(copsOper);

  if (isByuBrandText(simSpn) || isByuBrandText(copsOper)) {
    simVerifiedByU = true;
    if (lastKnownSimId.length() > 0) {
      verifiedByUSimId = lastKnownSimId;
    }
    currentOperator = "by.U";
  } else if (spnConfirmsNonByU || copsConfirmsOtherNet) {
    // Bukti SIM/jaringan bukan by.U: jangan pertahankan identitas by.U lama
    resetByuVerification();
    currentOperator = (copsOper.length() > 0) ? copsOper : simSpn;
  } else if (simVerifiedByU && (verifiedByUSimId.length() == 0 || verifiedByUSimId == lastKnownSimId) &&
             (isTelkomselHost || copsOper.length() == 0)) {
    // Pertahankan identitas by.U hanya bila SIM yang sama sudah terverifikasi dari CSPN/USSD
    currentOperator = "by.U";
  } else if (copsOper.length() > 0) {
    currentOperator = copsOper;
  } else if (simSpn.length() > 0) {
    currentOperator = simSpn;
  } else {
    currentOperator = "";
  }

  Serial.print("[OPERATOR] COPS=");
  Serial.print(copsOper.length() ? copsOper : "unknown");
  Serial.print(" | CSPN=");
  Serial.print(simSpn.length() ? simSpn : "unknown");
  Serial.print(" | VerifiedByU=");
  Serial.print(simVerifiedByU ? "yes" : "no");
  Serial.print(" -> ");
  Serial.println(currentOperator.length() ? currentOperator : "unknown");
}

void readSignalQuality() {
  String resp;
  resp.reserve(256);
  if (!sendATCommand("AT+CSQ", "OK", AT_TIMEOUT_MS, resp)) {
    currentSignal = -1;
    hasValidSignal = false;
    Serial.println("[SIGNAL] AT+CSQ failed -> unknown");
    return;
  }

  int idx = resp.indexOf("+CSQ:");
  if (idx < 0) {
    currentSignal = -1;
    hasValidSignal = false;
    Serial.println("[SIGNAL] Parse failed -> unknown");
    return;
  }

  int comma = resp.indexOf(',', idx);
  if (comma < 0) {
    currentSignal = -1;
    hasValidSignal = false;
    Serial.println("[SIGNAL] Invalid format -> unknown");
    return;
  }

  String rssiStr = resp.substring(idx + 5, comma);
  rssiStr.trim();
  if (!isDigitsOnly(rssiStr)) {
    currentSignal = -1;
    hasValidSignal = false;
    Serial.println("[SIGNAL] Non-numeric CSQ -> unknown");
    return;
  }

  int rssi = rssiStr.toInt();
  if (rssi >= 0 && rssi <= 31) {
    currentSignal = rssi;
    hasValidSignal = true;
    int dbm = -113 + (2 * rssi);
    Serial.print("[SIGNAL] CSQ=");
    Serial.print(rssi);
    Serial.print(" (");
    Serial.print(dbm);
    Serial.println(" dBm)");
  } else {
    // Nilai 99 atau di luar rentang 0..31 dianggap tidak diketahui
    currentSignal = -1;
    hasValidSignal = false;
    Serial.print("[SIGNAL] CSQ=");
    Serial.print(rssi);
    Serial.println(" (unknown)");
  }
}

// ============================================================================
// 6. PARSING USSD KUOTA & TANGGAL INDONESIA (BY.U)
// ============================================================================
bool isHexString(const String& s) {
  if (s.length() < 4 || (s.length() % 4) != 0) return false;
  for (size_t i = 0; i < s.length(); ++i) {
    if (!isxdigit(static_cast<unsigned char>(s[i]))) return false;
  }
  return true;
}

int hexVal(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
  if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
  return 0;
}

String decodeUcs2Hex(const String& hex) {
  String out;
  out.reserve(hex.length() / 4);
  for (size_t i = 0; i + 3 < hex.length(); i += 4) {
    uint16_t code = (hexVal(hex[i]) << 12) |
                    (hexVal(hex[i + 1]) << 8) |
                    (hexVal(hex[i + 2]) << 4) |
                    hexVal(hex[i + 3]);
    if (code >= 0x20 && code <= 0x7E) {
      out += static_cast<char>(code);
    } else if (code == '\n' || code == '\r') {
      out += ' ';
    }
  }
  return out;
}

// Cari kutip penutup URC +CUSD: <m>,"<pesan>",<dcs>\r\n (tidak terjebak kutip dari URC lain)
int findCusdClosingQuote(const String& buf, int q1) {
  for (int i = q1 + 1; i < buf.length(); ++i) {
    if (buf[i] != '"') continue;

    int j = i + 1;
    while (j < buf.length() && buf[j] == ' ') ++j;
    if (j >= buf.length()) return -1;

    if (buf[j] == '\r' || buf[j] == '\n') {
      return i;
    }
    if (buf[j] == ',') {
      int k = j + 1;
      while (k < buf.length() && (buf[k] == ' ' || isdigit(static_cast<unsigned char>(buf[k])))) {
        ++k;
      }
      if (k >= buf.length()) return -1;
      if (buf[k] == '\r' || buf[k] == '\n') {
        return i;
      }
    }
  }
  return -1;
}

bool hasCompleteCusdAt(const String& buf, int idx) {
  if (idx < 0) return false;
  int lineEnd = buf.indexOf('\n', idx);
  int q1 = buf.indexOf('"', idx);
  if (q1 < 0 || (lineEnd >= 0 && q1 > lineEnd)) {
    return lineEnd >= 0;
  }
  int q2 = findCusdClosingQuote(buf, q1);
  if (q2 < 0) return false;
  return buf.indexOf('\n', q2) >= 0;
}

int findLatestCompleteCusdStart(const String& buf, int startPos = 0) {
  int latest = -1;
  int pos = startPos;
  while (pos >= 0 && pos < static_cast<int>(buf.length())) {
    int idx = buf.indexOf("+CUSD:", pos);
    if (idx < 0) break;
    if (!hasCompleteCusdAt(buf, idx)) break;
    latest = idx;

    int lineEnd = buf.indexOf('\n', idx);
    int q1 = buf.indexOf('"', idx);
    if (q1 >= 0 && (lineEnd < 0 || q1 < lineEnd)) {
      int q2 = findCusdClosingQuote(buf, q1);
      int afterQ2 = (q2 >= 0) ? buf.indexOf('\n', q2) : -1;
      pos = (afterQ2 >= 0) ? (afterQ2 + 1) : static_cast<int>(buf.length());
    } else {
      pos = (lineEnd >= 0) ? (lineEnd + 1) : static_cast<int>(buf.length());
    }
  }
  return latest;
}

bool hasCompleteCusdResponse(const String& buf, int startPos = 0) {
  return findLatestCompleteCusdStart(buf, startPos) >= 0;
}

bool isValidDcs(int dcs) {
  // 3GPP TS 23.038: 0..15 = GSM 7-bit (1 = English, 15 = unspecified),
  // 16..17 = GSM/UCS2 + language, 64..79 = General Data Coding (72 = UCS2),
  // 240..247 = Data coding / message class.
  return (dcs >= 0 && dcs <= 17) ||
         (dcs >= 64 && dcs <= 79) ||
         (dcs >= 240 && dcs <= 247);
}

bool parseCusdUrcAt(const String& buf, int idx, int& status, String& message, int& dcs) {
  if (idx < 0) return false;

  int lineEnd = buf.indexOf('\n', idx);
  int firstComma = buf.indexOf(',', idx);
  int statusEnd = (firstComma >= 0 && (lineEnd < 0 || firstComma < lineEnd)) ? firstComma : lineEnd;
  String statusStr = (statusEnd >= 0) ? buf.substring(idx + 6, statusEnd) : buf.substring(idx + 6);
  statusStr.trim();
  if (!isDigitsOnly(statusStr)) return false;

  status = statusStr.toInt();
  if (status < 0 || status > 4) return false;

  dcs = 15;
  message = "";

  int q1 = buf.indexOf('"', idx);
  if (q1 < 0 || (lineEnd >= 0 && q1 > lineEnd)) {
    return true;
  }

  int q2 = findCusdClosingQuote(buf, q1);
  if (q2 <= q1) return false;

  String rawMsg = buf.substring(q1 + 1, q2);
  int commaAfter = buf.indexOf(',', q2);
  int endAfterQ2 = buf.indexOf('\n', q2);
  if (commaAfter >= 0 && (endAfterQ2 < 0 || commaAfter < endAfterQ2)) {
    String dcsStr = (endAfterQ2 >= 0) ? buf.substring(commaAfter + 1, endAfterQ2) : buf.substring(commaAfter + 1);
    dcsStr.trim();
    if (!isDigitsOnly(dcsStr)) return false;
    dcs = dcsStr.toInt();
  }
  if (!isValidDcs(dcs)) return false;

  bool isUcs2Dcs = (dcs == 17 || (dcs >= 72 && dcs <= 75));
  bool looksLikeUcs2Hex = isHexString(rawMsg) && rawMsg.length() >= 8 && rawMsg.startsWith("00");
  if ((isUcs2Dcs && isHexString(rawMsg)) || looksLikeUcs2Hex) {
    message = decodeUcs2Hex(rawMsg);
  } else {
    message = rawMsg;
  }
  message.replace("\r", " ");
  message.replace("\n", " ");
  message.trim();
  return true;
}

bool parseCusdUrc(const String& buf, int& status, String& message, int& dcs, int startPos = 0) {
  int idx = findLatestCompleteCusdStart(buf, startPos);
  if (idx < 0) {
    idx = buf.indexOf("+CUSD:", startPos);
  }
  return parseCusdUrcAt(buf, idx, status, message, dcs);
}

bool isValidCalendarDate(int year, int month, int day) {
  if (year < 2020 || year > 2100 || month < 1 || month > 12 || day < 1) {
    return false;
  }
  int daysInMonth[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
  bool leap = (year % 4 == 0 && year % 100 != 0) || (year % 400 == 0);
  if (leap && month == 2) {
    return day <= 29;
  }
  return day <= daysInMonth[month - 1];
}

String formatIsoDate(int year, int month, int day) {
  char buf[16];
  snprintf(buf, sizeof(buf), "%04d-%02d-%02d", year, month, day);
  return String(buf);
}

int parseIndonesianMonth(const String& token) {
  if (token == "jan" || token == "januari") return 1;
  if (token == "feb" || token == "februari") return 2;
  if (token == "mar" || token == "maret") return 3;
  if (token == "apr" || token == "april") return 4;
  if (token == "mei" || token == "may") return 5;
  if (token == "jun" || token == "juni") return 6;
  if (token == "jul" || token == "juli") return 7;
  if (token == "agu" || token == "agt" || token == "agustus" || token == "aug") return 8;
  if (token == "sep" || token == "sept" || token == "september") return 9;
  if (token == "okt" || token == "oktober" || token == "oct") return 10;
  if (token == "nov" || token == "november") return 11;
  if (token == "des" || token == "desember" || token == "dec") return 12;
  return 0;
}

bool extractValidExpiryDate(const String& text, String& outIsoDate) {
  outIsoDate = "";

  // 1) Format numerik dd/mm/yyyy, dd-mm-yyyy, atau yyyy-mm-dd
  for (int i = 0; i + 9 < text.length(); ++i) {
    if (isdigit(static_cast<unsigned char>(text[i])) &&
        isdigit(static_cast<unsigned char>(text[i + 1])) &&
        (text[i + 2] == '/' || text[i + 2] == '-') &&
        isdigit(static_cast<unsigned char>(text[i + 3])) &&
        isdigit(static_cast<unsigned char>(text[i + 4])) &&
        text[i + 5] == text[i + 2] &&
        isdigit(static_cast<unsigned char>(text[i + 6])) &&
        isdigit(static_cast<unsigned char>(text[i + 7])) &&
        isdigit(static_cast<unsigned char>(text[i + 8])) &&
        isdigit(static_cast<unsigned char>(text[i + 9]))) {
      int dd = text.substring(i, i + 2).toInt();
      int mm = text.substring(i + 3, i + 5).toInt();
      int yyyy = text.substring(i + 6, i + 10).toInt();
      if (isValidCalendarDate(yyyy, mm, dd)) {
        outIsoDate = formatIsoDate(yyyy, mm, dd);
        return true;
      }
    }

    if (isdigit(static_cast<unsigned char>(text[i])) &&
        isdigit(static_cast<unsigned char>(text[i + 1])) &&
        isdigit(static_cast<unsigned char>(text[i + 2])) &&
        isdigit(static_cast<unsigned char>(text[i + 3])) &&
        text[i + 4] == '-' &&
        isdigit(static_cast<unsigned char>(text[i + 5])) &&
        isdigit(static_cast<unsigned char>(text[i + 6])) &&
        text[i + 7] == '-' &&
        isdigit(static_cast<unsigned char>(text[i + 8])) &&
        isdigit(static_cast<unsigned char>(text[i + 9]))) {
      int yyyy = text.substring(i, i + 4).toInt();
      int mm = text.substring(i + 5, i + 7).toInt();
      int dd = text.substring(i + 8, i + 10).toInt();
      if (isValidCalendarDate(yyyy, mm, dd)) {
        outIsoDate = formatIsoDate(yyyy, mm, dd);
        return true;
      }
    }
  }

  // 2) Format nama bulan Indonesia/Inggris: "25 Des 2026" atau "15-Nov-2026"
  String lower = text;
  lower.toLowerCase();
  for (int i = 0; i < lower.length(); ++i) {
    if (!isdigit(static_cast<unsigned char>(lower[i]))) continue;
    if (i > 0 && isdigit(static_cast<unsigned char>(lower[i - 1]))) continue;

    int dStart = i;
    int dEnd = i;
    while (dEnd < lower.length() && isdigit(static_cast<unsigned char>(lower[dEnd]))) ++dEnd;
    if (dEnd - dStart < 1 || dEnd - dStart > 2) continue;
    int dd = lower.substring(dStart, dEnd).toInt();

    int mStart = dEnd;
    while (mStart < lower.length() && (lower[mStart] == ' ' || lower[mStart] == '-')) ++mStart;
    int mEnd = mStart;
    while (mEnd < lower.length() && isalpha(static_cast<unsigned char>(lower[mEnd]))) ++mEnd;
    if (mEnd <= mStart) continue;

    int mm = parseIndonesianMonth(lower.substring(mStart, mEnd));
    if (mm == 0) continue;

    int yStart = mEnd;
    while (yStart < lower.length() && (lower[yStart] == ' ' || lower[yStart] == '-')) ++yStart;
    if (yStart + 4 <= lower.length() &&
        isdigit(static_cast<unsigned char>(lower[yStart])) &&
        isdigit(static_cast<unsigned char>(lower[yStart + 1])) &&
        isdigit(static_cast<unsigned char>(lower[yStart + 2])) &&
        isdigit(static_cast<unsigned char>(lower[yStart + 3]))) {
      int yyyy = lower.substring(yStart, yStart + 4).toInt();
      if (isValidCalendarDate(yyyy, mm, dd)) {
        outIsoDate = formatIsoDate(yyyy, mm, dd);
        return true;
      }
    }
  }

  return false;
}

bool hasAnyKeyword(const String& text, const char* const* words, size_t count) {
  for (size_t i = 0; i < count; ++i) {
    if (text.indexOf(words[i]) >= 0) return true;
  }
  return false;
}

// Parsing ketat: hanya menerima jika kuota & masa aktif valid (bukan promo/error/menu).
bool parseByuUssdQuota(const String& text, float& outQuotaGb, String& outExpiredDate) {
  outQuotaGb = 0.0f;
  outExpiredDate = "";

  String lower = text;
  lower.toLowerCase();

  const char* errorWords[] = {
    "gagal", "error", "maaf", "tidak dapat", "coba lagi",
    "gangguan", "tidak tersedia", "tidak terdaftar", "invalid"
  };
  const char* positiveWords[] = {"sisa", "kuota", "internet", "utama", "data"};
  const char* offerWords[] = {
    "beli", "aktifkan", "daftar", "promo", "diskon",
    "rp.", "rp ", "mulai ", "hanya ", "cuma ", "pilih paket"
  };

  bool hasPositiveCtx = hasAnyKeyword(lower, positiveWords, sizeof(positiveWords) / sizeof(positiveWords[0]));
  if (hasAnyKeyword(lower, errorWords, sizeof(errorWords) / sizeof(errorWords[0])) && !hasPositiveCtx) {
    return false;
  }
  if (!hasPositiveCtx) {
    return false;
  }

  // Masa aktif wajib terbaca valid; jika tidak, seluruh pemeriksaan ditandai failed
  if (!extractValidExpiryDate(text, outExpiredDate)) {
    return false;
  }

  bool foundPositiveQuota = false;
  float positiveQuotaGb = 0.0f;
  bool foundZeroQuota = false;

  for (int i = 0; i < lower.length(); ++i) {
    if (!isdigit(static_cast<unsigned char>(lower[i]))) continue;
    if (i > 0 && isalpha(static_cast<unsigned char>(lower[i - 1]))) continue;

    int numStart = i;
    bool seenSep = false;
    while (i < lower.length()) {
      char c = lower[i];
      if (isdigit(static_cast<unsigned char>(c))) {
        ++i;
      } else if ((c == '.' || c == ',') && !seenSep &&
                 i + 1 < lower.length() && isdigit(static_cast<unsigned char>(lower[i + 1]))) {
        seenSep = true;
        ++i;
      } else {
        break;
      }
    }

    String numStr = lower.substring(numStart, i);
    numStr.replace(',', '.');

    int unitPos = i;
    while (unitPos < lower.length() && lower[unitPos] == ' ') ++unitPos;
    if (unitPos + 1 >= lower.length()) continue;

    String unit = lower.substring(unitPos, unitPos + 2);
    if (unit != "gb" && unit != "mb" && unit != "kb") continue;
    if (unitPos + 2 < lower.length() && isalpha(static_cast<unsigned char>(lower[unitPos + 2]))) continue;

    // Abaikan angka yang berada di konteks penawaran pembelian/harga paket
    int winStart = (numStart > 40) ? (numStart - 40) : 0;
    int winEnd = (unitPos + 25 < lower.length()) ? (unitPos + 25) : lower.length();
    String ctx = lower.substring(winStart, winEnd);
    if (hasAnyKeyword(ctx, offerWords, sizeof(offerWords) / sizeof(offerWords[0]))) {
      continue;
    }

    float val = numStr.toFloat();
    float gb = (unit == "gb") ? val : (unit == "mb" ? val / 1024.0f : val / (1024.0f * 1024.0f));
    if (gb < 0.0f || gb > 10000.0f) continue;

    if (gb > 0.0f) {
      positiveQuotaGb = gb;
      foundPositiveQuota = true;
      break;
    }
    // Simpan kandidat 0 hanya sementara; tetap cari apakah ada kuota utama > 0 berikutnya
    foundZeroQuota = true;
  }

  if (foundPositiveQuota) {
    outQuotaGb = positiveQuotaGb;
    return true;
  }
  if (foundZeroQuota && lower.indexOf("sisa") >= 0) {
    outQuotaGb = 0.0f;
    return true;
  }

  outExpiredDate = "";
  return false;
}

// ============================================================================
// 7. STATE MACHINE USSD NON-BLOCKING
// ============================================================================
bool hasUndeliveredSuccessQuota() {
  return (pendingQuotaStatus == "success" &&
          hasPendingQuotaValue &&
          pendingExpiredDate.length() > 0);
}

void cancelUssdSession() {
  String resp;
  resp.reserve(128);
  sendATCommand("AT+CUSD=2", "OK", 1000UL, resp, false);
}

void failUssdSession(const char* reason, bool markDirty = true) {
  Serial.println(reason);
  if (ussdResp.length() > 0) {
    Serial.print("[USSD][RAW] ");
    Serial.println(formatDebugEscaped(ussdResp));
  }
  ussdSessionDirty = markDirty;
  ussdOkEndPos = -1;
  if (hasUndeliveredSuccessQuota()) {
    Serial.println("[USSD] Preserving pending valid quota until delivered");
  } else {
    pendingQuotaStatus = "failed";
    hasPendingQuotaValue = false;
    pendingExpiredDate = "";
    ++quotaGeneration;
  }
  ussdState = USSD_IDLE;
}

bool sendUssdStep(size_t stepIdx) {
  char cmd[48];
  snprintf(cmd, sizeof(cmd), "AT+CUSD=1,\"%s\",15", USSD_STEPS[stepIdx]);

  Serial.print("[USSD] Step ");
  Serial.print(stepIdx + 1);
  Serial.print(": ");
  Serial.println(cmd);

  ussdResp = "";
  ussdResp.reserve(256);
  ussdOkEndPos = -1;
  drainModemInput();
  ussdSessionDirty = true;
  modem.println(cmd);
  ussdStepStartMs = millis();
  ussdState = USSD_WAIT_AT_OK;
  return true;
}

void beginUssdFirstStep() {
  String resp;
  resp.reserve(128);
  drainModemInput();
  sendATCommand("AT+CSCS=\"IRA\"", "OK", AT_TIMEOUT_MS, resp, false);

  ussdSessionStartMs = millis();
  ussdStepIndex = 0;
  ussdFinalMessage = "";
  ussdLastStatus = -1;
  sendUssdStep(0);
}

void startUssdQuotaCheck() {
  if (ussdState != USSD_IDLE) return;

  Serial.println("[USSD] Starting quota check...");
  if (!checkNetworkRegistered()) {
    failUssdSession("[USSD] Network not registered, aborting", ussdSessionDirty);
    return;
  }

  if (ussdSessionDirty) {
    Serial.println("[USSD] Cleaning previous dirty session (AT+CUSD=2 + settle)...");
    cancelUssdSession();
    ussdCancelStartMs = millis();
    ussdState = USSD_WAIT_CANCEL_SETTLE;
    return;
  }

  beginUssdFirstStep();
}

void stepUssdStateMachine() {
  if (ussdState == USSD_IDLE) return;

  unsigned long now = millis();

  if (ussdState == USSD_WAIT_CANCEL_SETTLE) {
    pollIdleModemUrc();
    if (now - ussdCancelStartMs >= USSD_CANCEL_SETTLE_MS) {
      drainModemInput();
      ussdSessionDirty = false;
      beginUssdFirstStep();
    }
    return;
  }

  while (modem.available()) {
    char c = static_cast<char>(modem.read());
    if (ussdResp.length() < MAX_MODEM_RESP_LEN) {
      ussdResp += c;
    }
  }

  if (now - ussdSessionStartMs >= USSD_SESSION_MAX_MS) {
    failUssdSession("[USSD] Session total timeout", true);
    return;
  }

  if (hasModemError(ussdResp)) {
    failUssdSession("[USSD] Modem returned error", true);
    return;
  }

  if (ussdState == USSD_WAIT_AT_OK) {
    int okEnd = findExactLineEnd(ussdResp, "OK");
    if (okEnd >= 0) {
      Serial.println("[USSD] AT+CUSD -> OK");
      ussdOkEndPos = okEnd;
      ussdState = USSD_WAIT_URC;
    } else if (now - ussdStepStartMs >= USSD_AT_OK_TIMEOUT_MS) {
      if (hasCompleteCusdResponse(ussdResp, 0)) {
        // Jangan buang respons +CUSD yang valid jika tiba tanpa/mendahului OK
        Serial.println("[USSD] +CUSD received before/without OK, proceeding");
        ussdOkEndPos = -1;
        ussdState = USSD_WAIT_URC;
      } else {
        failUssdSession("[USSD] AT+CUSD OK timeout", true);
        return;
      }
    }
  }

  if (ussdState == USSD_WAIT_URC) {
    int parseIdx = -1;
    if (ussdOkEndPos >= 0) {
      parseIdx = findLatestCompleteCusdStart(ussdResp, ussdOkEndPos);
      if (parseIdx < 0) {
        int preOkIdx = findLatestCompleteCusdStart(ussdResp, 0);
        if (preOkIdx >= 0 && preOkIdx < ussdOkEndPos) {
          int preStatus = -1;
          int preDcs = 15;
          String preMsg;
          if (parseCusdUrcAt(ussdResp, preOkIdx, preStatus, preMsg, preDcs) &&
              preStatus == 2 && preMsg.length() == 0) {
            // URC +CUSD: 2 kosong sebelum OK berasal dari pembatalan sesi sebelumnya
            Serial.println("[USSD] Ignored stale pre-OK +CUSD: 2");
            ussdResp = ussdResp.substring(ussdOkEndPos);
            ussdOkEndPos = 0;
          } else {
            // Respons valid datang mendahului OK: pertahankan
            parseIdx = preOkIdx;
          }
        }
      }
    } else {
      parseIdx = findLatestCompleteCusdStart(ussdResp, 0);
    }

    if (parseIdx < 0) {
      if (now - ussdStepStartMs >= USSD_STEP_TIMEOUT_MS) {
        failUssdSession("[USSD] +CUSD response timeout", true);
      }
      return;
    }

    Serial.print("[USSD][RAW] ");
    Serial.println(formatDebugEscaped(ussdResp));

    int dcs = 15;
    String msg;
    if (!parseCusdUrcAt(ussdResp, parseIdx, ussdLastStatus, msg, dcs)) {
      failUssdSession("[USSD] Invalid +CUSD URC", true);
      return;
    }

    if (ussdLastStatus == 2 && msg.length() == 0) {
      failUssdSession("[USSD] Terminated (m=2, no message)", false);
      return;
    }

    if (ussdLastStatus == 4) {
      failUssdSession("[USSD] Operation not supported (m=4)", false);
      return;
    }

    Serial.print("[USSD] Response (m=");
    Serial.print(ussdLastStatus);
    Serial.print(", dcs=");
    Serial.print(dcs);
    Serial.print("): ");
    Serial.println(msg);

    if (isByuBrandText(msg)) {
      simVerifiedByU = true;
      if (lastKnownSimId.length() > 0) {
        verifiedByUSimId = lastKnownSimId;
      }
      currentOperator = "by.U";
    }

    ussdFinalMessage = msg;

    if (ussdLastStatus == 1 && (ussdStepIndex + 1 < USSD_STEP_COUNT)) {
      ++ussdStepIndex;
      sendUssdStep(ussdStepIndex);
      return;
    }

    // Sesi selesai: m=0 atau m=2 (dengan pesan akhir) sudah ditutup jaringan; m=1 di langkah akhir ditandai dirty
    ussdSessionDirty = (ussdLastStatus == 1);

    float parsedQuotaGb = 0.0f;
    String parsedExpiry = "";
    if (ussdFinalMessage.length() > 0 && parseByuUssdQuota(ussdFinalMessage, parsedQuotaGb, parsedExpiry)) {
      pendingQuotaStatus = "success";
      pendingQuotaGb = parsedQuotaGb;
      hasPendingQuotaValue = true;
      pendingExpiredDate = parsedExpiry;
      ++quotaGeneration;

      Serial.print("[USSD] Parsed quota: ");
      Serial.print(parsedQuotaGb, 3);
      Serial.print(" GB | Expired: ");
      Serial.println(parsedExpiry);
    } else if (hasUndeliveredSuccessQuota()) {
      Serial.println("[USSD] Quota/expiry unreadable, preserving pending valid quota");
    } else {
      pendingQuotaStatus = "failed";
      hasPendingQuotaValue = false;
      pendingExpiredDate = "";
      ++quotaGeneration;
      Serial.println("[USSD] Quota/expiry unreadable (marked failed, no fake zero)");
    }

    ussdOkEndPos = -1;
    ussdState = USSD_IDLE;
  }
}

// ============================================================================
// 8. HTTP POST HEARTBEAT & TELEMETRI (A7670E -> FLASK)
// ============================================================================
String jsonEscape(const String& s) {
  String out;
  out.reserve(s.length());
  for (size_t i = 0; i < s.length(); ++i) {
    char c = s[i];
    if (c == '"' || c == '\\') out += '\\';
    if (static_cast<unsigned char>(c) >= 0x20) out += c;
  }
  return out;
}

String buildTelemetryPayload() {
  String json;
  json.reserve(256);
  json = "{";
  json += "\"device_id\":\"";
  json += DEVICE_ID;
  json += "\",\"source\":\"hardware\"";

  json += ",\"operator\":";
  if (currentOperator.length() > 0) {
    json += "\"";
    json += jsonEscape(currentOperator);
    json += "\"";
  } else {
    json += "null";
  }

  json += ",\"signal\":";
  if (hasValidSignal) {
    json += String(currentSignal);
  } else {
    json += "null";
  }

  json += ",\"quota_status\":\"";
  json += pendingQuotaStatus;
  json += "\"";

  json += ",\"quota\":";
  if (pendingQuotaStatus == "success" && hasPendingQuotaValue) {
    json += String(pendingQuotaGb, 3);
  } else {
    json += "null";
  }

  json += ",\"expired_date\":";
  if (pendingQuotaStatus == "success" && pendingExpiredDate.length() > 0) {
    json += "\"";
    json += jsonEscape(pendingExpiredDate);
    json += "\"";
  } else {
    json += "null";
  }

  json += "}";
  return json;
}

void closeHttpSession() {
  String resp;
  resp.reserve(128);
  sendATCommand("AT+HTTPTERM", "OK", 1500UL, resp, false);
}

bool parseHttpAction(const String& buf, int& statusCode, int& contentLength) {
  int idx = buf.indexOf("+HTTPACTION:");
  if (idx < 0) return false;

  int lineEnd = buf.indexOf('\n', idx);
  String line = (lineEnd >= 0) ? buf.substring(idx, lineEnd) : buf.substring(idx);
  line.trim();

  int c1 = line.indexOf(',');
  int c2 = (c1 >= 0) ? line.indexOf(',', c1 + 1) : -1;
  if (c1 < 0 || c2 < 0) return false;

  statusCode = line.substring(c1 + 1, c2).toInt();
  contentLength = line.substring(c2 + 1).toInt();
  return statusCode > 0;
}

bool parseHttpReadHeader(const String& resp, int& dataLen, int& bodyStart) {
  int hdrPos = resp.indexOf("+HTTPREAD:");
  if (hdrPos < 0) return false;

  int nl = resp.indexOf('\n', hdrPos);
  if (nl < 0) return false;

  String hdr = resp.substring(hdrPos + 10, nl);
  hdr.trim();
  int comma = hdr.indexOf(',');
  if (comma >= 0) {
    hdr = hdr.substring(comma + 1);
    hdr.trim();
  }
  if (!isDigitsOnly(hdr)) return false;

  dataLen = hdr.toInt();
  bodyStart = nl + 1;
  return true;
}

void readAndPrintHttpBody(int contentLength) {
  if (contentLength <= 0) return;
  int readLen = (contentLength > 1024) ? 1024 : contentLength;

  char cmd[48];
  snprintf(cmd, sizeof(cmd), "AT+HTTPREAD=0,%d", readLen);

  String resp;
  resp.reserve(384);
  drainModemInput();
  modem.println(cmd);

  unsigned long start = millis();
  int parsedLen = -1;
  int bodyStart = -1;

  while (millis() - start < HTTP_READ_TIMEOUT_MS) {
    while (modem.available()) {
      char c = static_cast<char>(modem.read());
      if (resp.length() < MAX_MODEM_RESP_LEN) {
        resp += c;
      }
    }

    if (hasModemError(resp)) break;

    if (parsedLen < 0) {
      parseHttpReadHeader(resp, parsedLen, bodyStart);
    }

    if (parsedLen == 0 || findExactLineEnd(resp, "+HTTPREAD: 0") >= 0) {
      break;
    }

    if (parsedLen > 0 && bodyStart >= 0) {
      int bodyEnd = bodyStart + parsedLen;
      if (static_cast<int>(resp.length()) >= bodyEnd) {
        if (findExactLineEnd(resp, "OK", bodyEnd) >= 0 ||
            findExactLineEnd(resp, "+HTTPREAD: 0", bodyEnd) >= 0) {
          break;
        }
      }
    }
    yield();
  }

  Serial.print("[HTTP] Server body: ");
  if (parsedLen > 0 && bodyStart >= 0 && static_cast<int>(resp.length()) >= bodyStart) {
    int avail = static_cast<int>(resp.length()) - bodyStart;
    int take = (avail >= parsedLen) ? parsedLen : avail;
    String body = resp.substring(bodyStart, bodyStart + take);
    body.trim();
    Serial.println(body);
  } else {
    Serial.println(formatDebugEscaped(resp));
  }
}

bool sendHeartbeat() {
  String resp;
  resp.reserve(256);

  // Snapshot status & generasi kuota sebelum transaksi HTTP dimulai
  uint32_t sentGeneration = quotaGeneration;
  String sentQuotaStatus = pendingQuotaStatus;
  String payload = buildTelemetryPayload();

  closeHttpSession();

  Serial.println("[HTTP] Initializing...");
  if (!sendATCommand("AT+HTTPINIT", "OK", HTTP_INIT_TIMEOUT_MS, resp)) {
    Serial.println("[HTTP] AT+HTTPINIT failed");
    closeHttpSession();
    return false;
  }

  if (!sendATCommand("AT+HTTPPARA=\"SSLCFG\",0", "OK", AT_TIMEOUT_MS, resp)) {
    Serial.println("[HTTP] SSLCFG failed");
    closeHttpSession();
    return false;
  }

  String urlCmd = String("AT+HTTPPARA=\"URL\",\"") + API_URL + "\"";
  if (!sendATCommand(urlCmd.c_str(), "OK", AT_TIMEOUT_MS, resp)) {
    Serial.println("[HTTP] URL setup failed");
    closeHttpSession();
    return false;
  }

  if (!sendATCommand("AT+HTTPPARA=\"CONTENT\",\"application/json\"", "OK", AT_TIMEOUT_MS, resp)) {
    Serial.println("[HTTP] CONTENT setup failed");
    closeHttpSession();
    return false;
  }

  char dataCmd[40];
  snprintf(dataCmd, sizeof(dataCmd), "AT+HTTPDATA=%u,5000", static_cast<unsigned>(payload.length()));

  if (!sendATCommand(dataCmd, "DOWNLOAD", 5000UL, resp)) {
    Serial.println("[HTTP] HTTPDATA DOWNLOAD prompt failed");
    closeHttpSession();
    return false;
  }

  resp = "";
  modem.print(payload);
  if (!waitModemToken("OK", resp, 5000UL)) {
    Serial.println("[HTTP] Payload upload failed");
    closeHttpSession();
    return false;
  }

  Serial.print("[HTTP] Payload: ");
  Serial.println(payload);
  Serial.println("[HTTP] Sending heartbeat...");
  if (!sendATCommand("AT+HTTPACTION=1", "OK", 5000UL, resp)) {
    Serial.println("[HTTP] AT+HTTPACTION failed");
    closeHttpSession();
    return false;
  }

  if (!hasCompleteLineAfter(resp, resp.indexOf("+HTTPACTION:"))) {
    if (!waitModemToken("+HTTPACTION:", resp, HTTP_ACTION_TIMEOUT_MS, true, true)) {
      Serial.println("[HTTP] +HTTPACTION timeout");
      closeHttpSession();
      return false;
    }
  }

  int statusCode = 0;
  int contentLength = 0;
  if (!parseHttpAction(resp, statusCode, contentLength)) {
    Serial.print("[HTTP] Invalid +HTTPACTION response: ");
    Serial.println(resp);
    closeHttpSession();
    return false;
  }

  Serial.print("[HTTP] Response: ");
  Serial.println(statusCode);
  readAndPrintHttpBody(contentLength);
  closeHttpSession();

  if (statusCode == 201 || statusCode == 200) {
    Serial.println("[HTTP] Heartbeat successful");
    // Reset status "success" maupun "failed" hanya jika payload generasi yang sama sudah terkirim
    if (quotaGeneration == sentGeneration &&
        (sentQuotaStatus == "success" || sentQuotaStatus == "failed")) {
      pendingQuotaStatus = "unknown";
      hasPendingQuotaValue = false;
      pendingExpiredDate = "";
    }
    return true;
  }

  return false;
}

// ============================================================================
// 9. SETUP & MAIN LOOP (NON-BLOCKING & ANTI-KONFLIK UART)
// ============================================================================
void setup() {
  Serial.begin(115200);
  modem.begin(115200, SERIAL_8N1, MODEM_RX, MODEM_TX);
  ussdResp.reserve(256);
  idleUrcLine.reserve(256);

  Serial.println();
  Serial.println("=== QUOTANODE TELEMETRY & USSD MONITORING ===");
  Serial.println(FIRMWARE_MODE_DEV ? "[MODE] DEVELOPMENT" : "[MODE] NORMAL");
  modemReady = ensureModemReady(3);
}

void loop() {
  // 1) Proses state machine USSD (non-blocking) sebelum cek jadwal heartbeat
  if (ussdState != USSD_IDLE) {
    stepUssdStateMachine();
  } else {
    pollIdleModemUrc();
  }

  unsigned long now = millis();

  // 2) Siklus Heartbeat 30 detik (prioritas utama; paksa tutup USSD jika masih menggantung)
  if (firstCyclePending || (now - lastHeartbeatMs >= HEARTBEAT_INTERVAL_MS)) {
    firstCyclePending = false;
    lastHeartbeatMs = now;

    if (ussdState != USSD_IDLE) {
      Serial.println("[USSD] Preempted by heartbeat schedule");
      if (ussdState != USSD_WAIT_CANCEL_SETTLE) {
        cancelUssdSession();
      }
      drainModemInput();
      ussdSessionDirty = true;
      ussdOkEndPos = -1;
      ussdState = USSD_IDLE;
      if (hasUndeliveredSuccessQuota()) {
        Serial.println("[USSD] Preserving pending valid quota across preemption");
      }
    }

    if (!modemReady) {
      modemReady = ensureModemReady(2);
    }

    if (modemReady) {
      bool netReg = checkNetworkRegistered();
      bool netChanged = (netReg != lastNetRegistered);
      lastNetRegistered = netReg;

      if (!netReg) {
        Serial.println("[NET] Not registered yet");
      }

      if (firstSignalPending || (now - lastSignalMs >= SIGNAL_INTERVAL_MS)) {
        firstSignalPending = false;
        lastSignalMs = now;
        readSignalQuality();
      }

      bool needOperatorRead = firstOperatorPending ||
                              (OPERATOR_INTERVAL_MS > 0 && (now - lastOperatorMs >= OPERATOR_INTERVAL_MS)) ||
                              netChanged ||
                              (netReg && currentOperator.length() == 0);
      if (needOperatorRead) {
        firstOperatorPending = false;
        lastOperatorMs = now;
        readOperatorInfo();
      }

      if (!sendHeartbeat()) {
        Serial.println("[HTTP] Request failed");
        String ping;
        if (!sendATCommand("AT", "OK", 1500UL, ping)) {
          modemReady = false;
        }
      }
    }
  }

  // 3) Mulai sesi USSD hanya jika idle dan sisa waktu ke heartbeat cukup untuk 1 sesi penuh + margin
  now = millis();
  unsigned long elapsedSinceHeartbeat = now - lastHeartbeatMs;
  unsigned long remainingBeforeHeartbeat = (elapsedSinceHeartbeat < HEARTBEAT_INTERVAL_MS)
                                             ? (HEARTBEAT_INTERVAL_MS - elapsedSinceHeartbeat)
                                             : 0UL;
  const unsigned long USSD_MIN_WINDOW_MS = USSD_SESSION_MAX_MS + 2000UL;
  if (modemReady && ussdState == USSD_IDLE &&
      remainingBeforeHeartbeat >= USSD_MIN_WINDOW_MS &&
      (firstUssdPending || (now - lastUssdMs >= USSD_INTERVAL_MS))) {
    firstUssdPending = false;
    lastUssdMs = now;
    startUssdQuotaCheck();
  }

  yield();
}
