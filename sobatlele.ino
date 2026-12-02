// ================================================================
// Projek UAS 3.3 - Pemantauan Kolam Lele berbasis IoT
// ESP32: DS18B20 (suhu) + pH + Turbidity + Ultrasonik AJ-SR04M + LED
// Alur: baca sensor -> nilai tingkat -> LED -> Serial -> MQTT
//
// Pustaka (Library Manager): PubSubClient, OneWire, DallasTemperature
// ================================================================
#include <WiFi.h>
#include <time.h>
#include <sys/time.h>
#include <PubSubClient.h>
#include <OneWire.h>
#include <DallasTemperature.h>

// ================================================================
// 1. KONFIGURASI YANG PERLU DISESUAIKAN
// ================================================================

// ---------- Jaringan ----------
const char* WIFI_SSID = "NAMA_WIFI";
const char* WIFI_PASS = "PASSWORD_WIFI";

// ---------- MQTT (harus sama dengan Pengaturan di dashboard) ----------
const char*    MQTT_HOST   = "broker.hivemq.com";
const uint16_t MQTT_PORT   = 1883;
const char*    TOPIK_DASAR = "unsika/lele/kolam1";
const char*    ID_KOLAM    = "kolam1";

// ---------- Waktu (NTP) ----------
const char* NTP_1 = "pool.ntp.org";
const char* NTP_2 = "time.google.com";

// ---------- PIN ----------
const int PIN_PH        = 34;   // ADC1 - input saja
const int PIN_TURBIDITY = 32;   // ADC1 (jangan pakai ADC2: bentrok dengan Wi-Fi)
const int TRIG_PIN      = 5;
const int ECHO_PIN      = 18;   // beri pembagi tegangan bila echo AJ-SR04M 5 V
const int ONE_WIRE_BUS  = 4;    // DS18B20, pull-up 4.7k ke 3.3V
const int LED_MERAH     = 25;
const int LED_KUNING    = 26;
const int LED_HIJAU     = 27;
const bool LED_ACTIVE_LOW = false;   // true bila kaki umum LED ke 3.3V

// ---------- Kalibrasi pH ----------
const float PH_DIVIDER_FACTOR = 1.0;   // 1.5 jika pakai divider 10k/20k
const float PH_SLOPE    = -5.70;       // hasil kalibrasi
const float PH_OFFSET   = 21.34;       // hasil kalibrasi
const float PH_KOREKSI  = 4.3;         // sebelumnya -0.5; +2.2 agar buffer pH 7 terbaca 7.0

// ---------- Kalibrasi turbidity ----------
const float TURB_DIVIDER_FACTOR = 1.0;
const float V_JERNIH = 2.80;           // tegangan di air jernih
const float V_KERUH  = 0.50;           // tegangan di air sangat keruh

// ---------- Ultrasonik / level air ----------
// TINGGI_SENSOR_CM = jarak sensor ke dasar kolam. level = tinggi - jarak.
// LEVEL_NORMAL_CM  = tinggi air normal. Isi 0 untuk otomatis memakai
// pembacaan valid pertama setelah ESP32 menyala.
const float TINGGI_SENSOR_CM = 100.0;
const float LEVEL_NORMAL_CM  = 0.0;

// ================================================================
// 2. AMBANG BATAS (sama dengan dashboard)
// ================================================================
struct Batas { float bahayaMin, amanMin, amanMax, bahayaMax; };

const Batas B_SUHU   = {23.0, 25.0, 30.0,  33.0};   // deg C
const Batas B_PH     = { 6.0,  6.5,  8.5,   9.0};
const Batas B_JERNIH = {20.0, 50.0, 100.0, 100.0};  // persen

const float TURUN_WASPADA_PERSEN = 10.0;
const float TURUN_BAHAYA_PERSEN  = 25.0;
const float NAIK_WASPADA_CM      = 5.0;

// ================================================================
// 3. PARAMETER TEKNIS
// ================================================================
const float ADC_MAX = 4095.0;
const float VREF    = 3.3;
const int   JUMLAH_SAMPEL_PH   = 10;   // buang 2 terendah & 2 tertinggi
const int   JUMLAH_SAMPEL_TURB = 15;

const float SOUND_SPEED = 0.0343;              // cm/us (~20 C)
const unsigned long ECHO_TIMEOUT_US = 30000;
const float JARAK_MIN_CM = 20.0;               // blind zone AJ-SR04M
const float JARAK_MAX_CM = 450.0;
const int   JUMLAH_SAMPEL_US = 5;

const unsigned long TIMEOUT_SUHU_MS = 1000;
const float SUHU_VALID_MIN = 0.0, SUHU_VALID_MAX = 60.0;

const unsigned long LED_BLINK_MS = 300;

const unsigned long INTERVAL_MS  = 5000;
const unsigned long COBA_WIFI_MS = 10000;
const unsigned long COBA_MQTT_MS = 5000;

// ================================================================
// 4. STATE
// ================================================================
unsigned long waktuTerakhir = 0;
unsigned long waktuCobaWifi = 0;
unsigned long waktuCobaMqtt = 0;
bool wifiSebelumnya = false;
unsigned long jumlahTerkirim = 0;
unsigned long jumlahGagal    = 0;
unsigned long nomorSiklus    = 0;
float levelNormalCm = LEVEL_NORMAL_CM;

OneWire oneWire(ONE_WIRE_BUS);
DallasTemperature sensorSuhu(&oneWire);
WiFiClient wifiClient;
PubSubClient mqtt(wifiClient);
String topikData, topikStatus, clientId;

enum Tingkat { TK_NA, TK_AMAN, TK_WASPADA, TK_BAHAYA };   // NA = sensor galat
enum StatusSistem { STATUS_AMAN, STATUS_WASPADA, STATUS_BAHAYA, STATUS_ERROR };
StatusSistem statusSekarang = STATUS_ERROR;

// ================================================================
// UTILITAS
// ================================================================
void urutkan(float *arr, int n) {
  for (int i = 1; i < n; i++) {
    float key = arr[i];
    int j = i - 1;
    while (j >= 0 && arr[j] > key) {
      arr[j + 1] = arr[j];
      j--;
    }
    arr[j + 1] = key;
  }
}

float median(float *arr, int n) {
  urutkan(arr, n);
  if (n % 2) return arr[n / 2];
  return (arr[n / 2 - 1] + arr[n / 2]) / 2.0;
}

float rataRataTengah(float *arr, int n) {
  urutkan(arr, n);
  float total = 0;
  int jumlah = 0;
  for (int i = 2; i < n - 2; i++) {
    total += arr[i];
    jumlah++;
  }
  return total / jumlah;
}

float adcKeVolt(float adc) { return adc * (VREF / ADC_MAX); }

// Hanya informasi di Serial Monitor, tidak memengaruhi data atau status
const char* statusKoneksi(float vPin) {
  if (vPin < 0.1)  return "cek VCC/GND/kabel";
  if (vPin > 3.25) return "tegangan tinggi (ADC mungkin mentok)";
  return "NORMAL";
}

// ================================================================
// PENILAIAN TINGKAT
// ================================================================
Tingkat nilaiTingkat(float v, const Batas& b) {
  if (v >= b.amanMin && v <= b.amanMax)       return TK_AMAN;
  if (v >= b.bahayaMin && v <= b.bahayaMax)   return TK_WASPADA;
  return TK_BAHAYA;
}

Tingkat nilaiTingkatLevel(float turunPersen, float naikCm) {
  if (turunPersen >= TURUN_BAHAYA_PERSEN) return TK_BAHAYA;
  if (turunPersen >= TURUN_WASPADA_PERSEN || naikCm >= NAIK_WASPADA_CM) return TK_WASPADA;
  return TK_AMAN;
}

const char* labelTingkat(Tingkat t) {
  switch (t) {
    case TK_AMAN:    return "Normal";
    case TK_WASPADA: return "Waspada";
    case TK_BAHAYA:  return "Bahaya";
    default:         return "-";
  }
}

StatusSistem tentukanStatus(const Tingkat* t, int n) {
  bool adaGalat = false, adaBahaya = false, adaWaspada = false;
  for (int i = 0; i < n; i++) {
    if (t[i] == TK_NA)           adaGalat   = true;
    else if (t[i] == TK_BAHAYA)  adaBahaya  = true;
    else if (t[i] == TK_WASPADA) adaWaspada = true;
  }
  if (adaBahaya)  return STATUS_BAHAYA;
  if (adaGalat)   return STATUS_ERROR;
  if (adaWaspada) return STATUS_WASPADA;
  return STATUS_AMAN;
}

const char* namaStatus(StatusSistem s) {
  switch (s) {
    case STATUS_AMAN:    return "AMAN (hijau)";
    case STATUS_WASPADA: return "WASPADA (kuning)";
    case STATUS_BAHAYA:  return "BAHAYA (merah)";
    default:             return "ERROR SENSOR (semua LED kedip)";
  }
}

// ================================================================
// LED
// ================================================================
void setLED(bool merah, bool kuning, bool hijau) {
  if (LED_ACTIVE_LOW) { merah = !merah; kuning = !kuning; hijau = !hijau; }
  digitalWrite(LED_MERAH,  merah  ? HIGH : LOW);
  digitalWrite(LED_KUNING, kuning ? HIGH : LOW);
  digitalWrite(LED_HIJAU,  hijau  ? HIGH : LOW);
}

void updateLED() {
  static unsigned long waktuKedip = 0;
  static bool kedipNyala = false;
  switch (statusSekarang) {
    case STATUS_AMAN:    setLED(false, false, true);  break;
    case STATUS_WASPADA: setLED(false, true,  false); break;
    case STATUS_BAHAYA:  setLED(true,  false, false); break;
    default:
      if (millis() - waktuKedip >= LED_BLINK_MS) {
        waktuKedip = millis();
        kedipNyala = !kedipNyala;
      }
      setLED(kedipNyala, kedipNyala, kedipNyala);
      break;
  }
}

// ================================================================
// SUHU (DS18B20)
// ================================================================
void mulaiBacaSuhu() { sensorSuhu.requestTemperatures(); }

float ambilSuhuC() {
  unsigned long mulai = millis();
  while (!sensorSuhu.isConversionComplete()) {
    if (millis() - mulai > TIMEOUT_SUHU_MS) return DEVICE_DISCONNECTED_C;
    delay(5);
  }
  return sensorSuhu.getTempCByIndex(0);
}

bool suhuValid(float t) {
  return t != DEVICE_DISCONNECTED_C && t > SUHU_VALID_MIN && t < SUHU_VALID_MAX;
}

// ================================================================
// pH
// ================================================================
float bacaVoltPinPH() {
  float sampel[JUMLAH_SAMPEL_PH];
  for (int i = 0; i < JUMLAH_SAMPEL_PH; i++) {
    sampel[i] = analogRead(PIN_PH);
    delay(30);
  }
  return adcKeVolt(rataRataTengah(sampel, JUMLAH_SAMPEL_PH));
}

float hitungPH(float vPin) {
  float vSensor = vPin * PH_DIVIDER_FACTOR;
  float ph = PH_SLOPE * vSensor + PH_OFFSET + PH_KOREKSI;
  return constrain(ph, 0.0, 14.0);
}

// ================================================================
// TURBIDITY
// ================================================================
float bacaVoltPinTurbidity() {
  float sampel[JUMLAH_SAMPEL_TURB];
  for (int i = 0; i < JUMLAH_SAMPEL_TURB; i++) {
    sampel[i] = analogRead(PIN_TURBIDITY);
    delay(2);
  }
  return adcKeVolt(median(sampel, JUMLAH_SAMPEL_TURB));
}

float hitungKejernihan(float vPin) {
  float vSensor = vPin * TURB_DIVIDER_FACTOR;
  float persen = (vSensor - V_KERUH) / (V_JERNIH - V_KERUH) * 100.0;
  return constrain(persen, 0.0, 100.0);
}

// ================================================================
// ULTRASONIK
// ================================================================
float bacaJarakSekali() {
  digitalWrite(TRIG_PIN, LOW);
  delayMicroseconds(2);
  digitalWrite(TRIG_PIN, HIGH);
  delayMicroseconds(10);
  digitalWrite(TRIG_PIN, LOW);

  unsigned long durasi = pulseIn(ECHO_PIN, HIGH, ECHO_TIMEOUT_US);
  if (durasi == 0) return -1;
  return (durasi * SOUND_SPEED) / 2.0;
}

float bacaJarakCm() {
  float sampel[JUMLAH_SAMPEL_US];
  int valid = 0;
  for (int i = 0; i < JUMLAH_SAMPEL_US; i++) {
    float j = bacaJarakSekali();
    if (j >= JARAK_MIN_CM && j <= JARAK_MAX_CM) sampel[valid++] = j;
    delay(60);
  }
  if (valid == 0) return -1;
  return median(sampel, valid);
}

// ================================================================
// JARINGAN: Wi-Fi + MQTT
// ================================================================
void jagaWiFi() {
  if (WiFi.status() == WL_CONNECTED) {
    if (!wifiSebelumnya) {
      wifiSebelumnya = true;
      Serial.print("[WIFI] tersambung, IP: ");
      Serial.print(WiFi.localIP());
      Serial.print(" | RSSI: ");
      Serial.print(WiFi.RSSI());
      Serial.println(" dBm");
    }
    return;
  }
  if (wifiSebelumnya) {
    wifiSebelumnya = false;
    Serial.println("[WIFI] TERPUTUS - sensor tetap dibaca, data belum bisa dikirim");
  }
  unsigned long sekarang = millis();
  if (sekarang - waktuCobaWifi >= COBA_WIFI_MS) {
    waktuCobaWifi = sekarang;
    Serial.println("[WIFI] mencoba menyambung ulang...");
    WiFi.disconnect();
    WiFi.begin(WIFI_SSID, WIFI_PASS);
  }
}

void jagaMQTT() {
  if (WiFi.status() != WL_CONNECTED) return;
  if (mqtt.connected()) {
    mqtt.loop();
    return;
  }
  unsigned long sekarang = millis();
  if (waktuCobaMqtt != 0 && sekarang - waktuCobaMqtt < COBA_MQTT_MS) return;
  waktuCobaMqtt = sekarang;

  Serial.print("[MQTT] menyambung ke ");
  Serial.print(MQTT_HOST);
  Serial.print(" ... ");
  if (mqtt.connect(clientId.c_str(), nullptr, nullptr,
                   topikStatus.c_str(), 1, true, "offline")) {
    Serial.println("berhasil");
    mqtt.publish(topikStatus.c_str(), "online", true);
  } else {
    Serial.print("gagal, kode=");
    Serial.println(mqtt.state());
  }
}

void tambahAngka(char* buf, size_t sz, size_t& n, const char* kunci,
                 float nilai, int desimal, bool ok) {
  if (n >= sz) return;
  int w = ok ? snprintf(buf + n, sz - n, ",\"%s\":%.*f", kunci, desimal, nilai)
             : snprintf(buf + n, sz - n, ",\"%s\":null", kunci);
  if (w > 0) n += w;
}

// ================================================================
// SETUP & LOOP
// ================================================================
void setup() {
  Serial.begin(115200);

  pinMode(LED_MERAH, OUTPUT);
  pinMode(LED_KUNING, OUTPUT);
  pinMode(LED_HIJAU, OUTPUT);
  setLED(true,  false, false); delay(300);
  setLED(false, true,  false); delay(300);
  setLED(false, false, true);  delay(300);
  setLED(false, false, false);

  analogReadResolution(12);
  pinMode(PIN_PH, INPUT);
  pinMode(PIN_TURBIDITY, INPUT);
  analogSetPinAttenuation(PIN_PH, ADC_11db);
  analogSetPinAttenuation(PIN_TURBIDITY, ADC_11db);

  pinMode(TRIG_PIN, OUTPUT);
  pinMode(ECHO_PIN, INPUT);
  digitalWrite(TRIG_PIN, LOW);

  sensorSuhu.begin();
  sensorSuhu.setResolution(12);
  sensorSuhu.setWaitForConversion(false);

  topikData   = String(TOPIK_DASAR) + "/data";
  topikStatus = String(TOPIK_DASAR) + "/status";
  clientId    = "esp32-lele-" + String((uint32_t)ESP.getEfuseMac(), HEX);

  mqtt.setServer(MQTT_HOST, MQTT_PORT);
  mqtt.setBufferSize(768);
  mqtt.setKeepAlive(15);
  mqtt.setSocketTimeout(5);

  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);
  WiFi.begin(WIFI_SSID, WIFI_PASS);
  waktuCobaWifi = millis();
  configTime(0, 0, NTP_1, NTP_2);

  delay(500);
  Serial.println("=== Kolam Lele IoT: sensor + LED + Wi-Fi + MQTT siap ===");
  Serial.print("Jumlah sensor suhu terdeteksi: ");
  Serial.println(sensorSuhu.getDeviceCount());
  Serial.print("Topik data  : ");
  Serial.println(topikData);
  Serial.print("Topik status: ");
  Serial.println(topikStatus);
}

void loop() {
  jagaWiFi();
  jagaMQTT();
  updateLED();

  unsigned long sekarang = millis();
  if (waktuTerakhir != 0 && sekarang - waktuTerakhir < INTERVAL_MS) return;
  waktuTerakhir = sekarang;

  // --- 1. Baca sensor ---
  mulaiBacaSuhu();
  float vPH   = bacaVoltPinPH();
  float vTurb = bacaVoltPinTurbidity();
  float jarak = bacaJarakCm();
  float suhuC = ambilSuhuC();

  // --- 2. Validasi (hanya suhu dan jarak; pH dan turbidity selalu dianggap valid) ---
  bool suhuOk  = suhuValid(suhuC);
  bool jarakOk = (jarak >= 0 && jarak <= TINGGI_SENSOR_CM);

  // --- 3. Olah data ---
  float ph     = hitungPH(vPH);
  float jernih = hitungKejernihan(vTurb);
  float levelCm = 0, turunCm = 0, naikCm = 0, turunPersen = 0;
  if (jarakOk) {
    levelCm = TINGGI_SENSOR_CM - jarak;
    if (levelNormalCm <= 0) levelNormalCm = levelCm;
    turunCm = levelNormalCm - levelCm;
    if (turunCm < 0) { naikCm = -turunCm; turunCm = 0; }
    if (levelNormalCm > 0) turunPersen = turunCm / levelNormalCm * 100.0;
  }

  // --- 4. Tingkat tiap parameter & status sistem ---
  Tingkat tSuhu   = suhuOk  ? nilaiTingkat(suhuC, B_SUHU) : TK_NA;
  Tingkat tPH     = nilaiTingkat(ph, B_PH);
  Tingkat tJernih = nilaiTingkat(jernih, B_JERNIH);
  Tingkat tLevel  = jarakOk ? nilaiTingkatLevel(turunPersen, naikCm) : TK_NA;
  Tingkat semua[4] = {tSuhu, tPH, tJernih, tLevel};
  statusSekarang = tentukanStatus(semua, 4);
  updateLED();

  // --- 5. Serial Monitor ---
  Serial.println("---------------------------------------------------");
  Serial.print("[STATUS]    LED       : ");
  Serial.println(namaStatus(statusSekarang));

  Serial.print("[SUHU]      Nilai     : ");
  if (!suhuOk) {
    Serial.println("ERROR (cek kabel dan pull-up 4.7k)");
  } else {
    Serial.print(suhuC, 2);
    Serial.print(" C (");
    Serial.print(labelTingkat(tSuhu));
    Serial.println(")");
  }

  Serial.print("[pH]        Info      : ");
  Serial.println(statusKoneksi(vPH));
  Serial.print("[pH]        Tegangan  : ");
  Serial.print(vPH * PH_DIVIDER_FACTOR, 2);
  Serial.println(" V");
  Serial.print("[pH]        Nilai     : ");
  Serial.print(ph, 2);
  Serial.print(" (");
  Serial.print(labelTingkat(tPH));
  Serial.println(")");

  Serial.print("[TURBIDITY] Info      : ");
  Serial.println(statusKoneksi(vTurb));
  Serial.print("[TURBIDITY] Tegangan  : ");
  Serial.print(vTurb * TURB_DIVIDER_FACTOR, 2);
  Serial.println(" V");
  Serial.print("[TURBIDITY] Kejernihan: ");
  Serial.print(jernih, 0);
  Serial.print(" % (");
  Serial.print(labelTingkat(tJernih));
  Serial.println(")");

  Serial.print("[LEVEL]     Nilai     : ");
  if (!jarakOk) {
    Serial.println("ERROR (di luar jangkauan / di bawah 20 cm / tidak ada pantulan)");
  } else {
    Serial.print("jarak ");
    Serial.print(jarak, 1);
    Serial.print(" cm | level ");
    Serial.print(levelCm, 1);
    Serial.print(" cm | turun ");
    Serial.print(turunCm, 1);
    Serial.print(" cm = ");
    Serial.print(turunPersen, 1);
    Serial.print(" % | naik ");
    Serial.print(naikCm, 1);
    Serial.print(" cm (");
    Serial.print(labelTingkat(tLevel));
    Serial.println(")");
  }

  // --- 6. Susun JSON ---
  nomorSiklus++;
  struct timeval tv;
  gettimeofday(&tv, nullptr);
  bool waktuOk = (tv.tv_sec > 1700000000L);
  long long tsMs = waktuOk ? (long long)tv.tv_sec * 1000LL + tv.tv_usec / 1000 : 0;
  char buf[512];
  size_t n = 0;
  int w = snprintf(buf, sizeof(buf),
                   "{\"id\":\"%s\",\"seq\":%lu,\"ts\":%lld,\"up\":%lu,\"int_s\":%lu,\"rssi\":%d,\"status\":\"%s\"",
                   ID_KOLAM, nomorSiklus, tsMs, millis() / 1000, INTERVAL_MS / 1000,
                   WiFi.status() == WL_CONNECTED ? WiFi.RSSI() : 0,
                   statusSekarang == STATUS_AMAN    ? "aman" :
                   statusSekarang == STATUS_WASPADA ? "waspada" :
                   statusSekarang == STATUS_BAHAYA  ? "bahaya" : "error");
  if (w > 0) n = w;
  tambahAngka(buf, sizeof(buf), n, "suhu",     suhuC,  2, suhuOk);
  tambahAngka(buf, sizeof(buf), n, "v_ph",     vPH * PH_DIVIDER_FACTOR, 2, true);
  tambahAngka(buf, sizeof(buf), n, "ph",       ph,     2, true);
  tambahAngka(buf, sizeof(buf), n, "v_turb",   vTurb * TURB_DIVIDER_FACTOR, 2, true);
  tambahAngka(buf, sizeof(buf), n, "jernih",   jernih, 0, true);
  tambahAngka(buf, sizeof(buf), n, "jarak_cm", jarak,  1, jarakOk);
  tambahAngka(buf, sizeof(buf), n, "level_cm", levelCm, 1, jarakOk);
  tambahAngka(buf, sizeof(buf), n, "turun_cm", turunCm, 1, jarakOk);
  tambahAngka(buf, sizeof(buf), n, "turun_pct", turunPersen, 1, jarakOk);
  tambahAngka(buf, sizeof(buf), n, "naik_cm",  naikCm, 1, jarakOk);
  tambahAngka(buf, sizeof(buf), n, "level_normal_cm", levelNormalCm, 1, jarakOk);
  if (n < sizeof(buf)) {
    w = snprintf(buf + n, sizeof(buf) - n, ",\"err\":\"%s%s\"}",
                 suhuOk ? "" : "suhu,", jarakOk ? "" : "jarak,");
    if (w > 0) n += w;
  }
  bool jsonUtuh = (n < sizeof(buf));

  Serial.print("[WAKTU]     NTP       : ");
  Serial.print(waktuOk ? "tersinkron" : "belum tersinkron");
  Serial.print(" | seq ");
  Serial.println(nomorSiklus);

  // --- 7. Kirim via MQTT ---
  if (!jsonUtuh) {
    jumlahGagal++;
    Serial.println("[KIRIM]     GAGAL: JSON melebihi buffer, tidak dikirim");
  } else if (mqtt.connected()) {
    if (mqtt.publish(topikData.c_str(), buf)) {
      jumlahTerkirim++;
      Serial.print("[KIRIM]     TERKIRIM #");
      Serial.print(jumlahTerkirim);
      Serial.print(" -> ");
      Serial.println(topikData);
    } else {
      jumlahGagal++;
      Serial.println("[KIRIM]     GAGAL publish (pesan dibuang)");
    }
    Serial.println(buf);
  } else {
    jumlahGagal++;
    Serial.print("[KIRIM]     DITUNDA: ");
    Serial.println(WiFi.status() == WL_CONNECTED ? "broker MQTT belum tersambung"
                                                 : "Wi-Fi terputus");
    Serial.print("            total gagal/ditunda: ");
    Serial.println(jumlahGagal);
  }
}
