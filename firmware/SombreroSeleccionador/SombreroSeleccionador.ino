// Sombrero Seleccionador
// XIAO ESP32-C6 + MAX98357A + motor de la boca. Core "esp32" de Espressif 3.x
//
// Cableado:  D0 = motor (via transistor)   D1 = BCLK   D2 = LRC   D3 = DIN
//           D4 = boton del sombrero, entre D4 y GND
// Partition Scheme: "Default 4MB with spiffs". Da dos lugares para el firmware (el
// nuevo se prueba sin pisar el anterior) y 1.4 MB para frases, unos 2 minutos.
//
// Las frases viven en LittleFS y no se tocan al actualizar el firmware. Las de
// fabrica (audios.h) se copian solas la primera vez que arranca cada version.
//
// Protocolo de texto, igual por Bluetooth y por el monitor serie (115200):
//   HELLO                      -> HELLO SortingHat <version>, los ajustes y la lista
//   LIST                       -> SPACE <usado> <total>, LIST <cantidad>, PHRASE <id> <nombre>...
//   PLAY <id> / STOP           -> PLAYING <id> / IDLE
//   VOL <0-100>                -> VOL <n>      (se guarda)
//   MOTOR <0-100>              -> MOTOR <n>    fuerza de la boca (se guarda)
//   VARY <0-100>               -> VARY <n>     cuanto cambia la velocidad de la boca (se guarda)
//   MOUTH <0|1>                -> MOUTH <n>    mover la boca al hablar (se guarda)
//   BUTTON <HOUSE|RANDOM|OFF|id> -> BUTTON <x> que dice el boton (se guarda)
//   (al apretar el boton)      -> PRESSED
//   TESTMOTOR                  mueve la boca 1 segundo
//   NAME <id> <nombre> / DEL <id>   -> lista nueva
//   PUT <id|0> <bytes> <sha256>     sube una frase (0 = nueva) -> SEND <bloque>
//   FW <bytes> <sha256>             sube un firmware           -> SEND <bloque>
//     ...los datos van por UUID_DATOS... y al final:
//   DONE                       -> SAVED <id>  o  UPDATED (y reinicia)  o  ERR
//   ABORT                      cancela la subida
// Las respuestas terminan en '\n' y pueden llegar partidas en varios paquetes.

#include <BLE2902.h>
#include <BLEDevice.h>
#include <BLEServer.h>
#include <ESP_I2S.h>
#include <LittleFS.h>
#include <Preferences.h>
#include <Update.h>
#include <esp_ota_ops.h>
#include <freertos/stream_buffer.h>
#include <mbedtls/sha256.h>
#include "audios.h"

#define VERSION "1.4.0"
#define NOMBRE_BLE "Sombrero"
#define UUID_SERVICIO "5a0e0001-7c1b-4d3e-9b52-6f1d2c8e4a10"
#define UUID_COMANDO  "5a0e0002-7c1b-4d3e-9b52-6f1d2c8e4a10"  // app -> sombrero
#define UUID_ESTADO   "5a0e0003-7c1b-4d3e-9b52-6f1d2c8e4a10"  // sombrero -> app
#define UUID_DATOS    "5a0e0004-7c1b-4d3e-9b52-6f1d2c8e4a10"  // app -> sombrero, subidas

// La pagina busca esta marca en el .bin para no cargar el firmware de otro prop
const char MARCA[] = "SORTINGHAT-FW:" VERSION ";";

const int PIN_MOTOR = D0;
const int PIN_BCLK  = D1;
const int PIN_LRC   = D2;
const int PIN_DIN   = D3;
const int PIN_BOTON = D4;

const int MAX_COMANDO = 128;
const int MAX_FRASES = 60;
const char TEMPORAL[] = "/subida.tmp";

// ---------- Formato de una frase: cabecera de 48 bytes + IMA ADPCM mono ----------
struct Cabecera {
  char magia[4];      // "SND1"
  uint32_t hz;        // siempre AUDIO_HZ
  uint32_t muestras;
  char nombre[32];    // UTF-8 terminado en 0
  uint32_t reservado;
};
static_assert(sizeof(Cabecera) == 48, "cabecera");
const uint32_t AUDIO_HZ = 22050;

// ---------- Estado ----------
I2SClass i2s;
Preferences prefs;
QueueHandle_t cola;             // comandos; los llena Bluetooth, los atiende loop()
StreamBufferHandle_t entrada;   // bytes de una subida en curso
BLEServer *server = nullptr;
BLECharacteristic *estado = nullptr;
volatile bool conectado = false;
volatile bool reanunciar = false;
volatile uint16_t mtu = 23;

int volumen = 40;
int motor = 60;                 // 60% de 5 V = 3 V, prudente para un motor de juguete
int variacion = 50;             // 0 = velocidad pareja, 100 = cambios grandes
bool moverBoca = true;          // mover la boca al hablar
const int BOTON_CASA = -1, BOTON_AZAR = -2, BOTON_NADA = 0;
int accionBoton = BOTON_CASA;   // una de las anteriores, o el id de una frase
bool ajustesSinGuardar = false;
uint32_t ajustesCambio = 0;
uint32_t pruebaMotorHasta = 0;

File sonando;                   // frase en curso
int fraseId = 0;                // 0 = ninguna
uint32_t muestrasFaltan = 0;
int adpcmValor = 0, adpcmIndice = 0;
bool bocaActiva = false;
uint32_t bocaHasta = 0;

enum { NADA, SUBIDA_FRASE, SUBIDA_FIRMWARE };
int subida = NADA;
int subidaId = 0;
uint32_t subidaTotal = 0, subidaRecibido = 0, subidaUltimo = 0;
bool subidaFallo = false;
String subidaHash;
File subidaArchivo;
mbedtls_sha256_context sha;

bool firmwareConfirmado = false;

// ---------- Bluetooth ----------
void encolar(const char *texto, size_t largo) {
  char cmd[MAX_COMANDO] = {0};
  memcpy(cmd, texto, min(largo, (size_t)(MAX_COMANDO - 1)));
  xQueueSend(cola, cmd, 0);
}

class AlConectar : public BLEServerCallbacks {
  void onConnect(BLEServer *) override { conectado = true; }
  void onDisconnect(BLEServer *) override {
    conectado = false;
    reanunciar = true;
  }
};

class AlRecibirComando : public BLECharacteristicCallbacks {
  void onWrite(BLECharacteristic *c) override {
    String v = c->getValue();
    encolar(v.c_str(), v.length());
  }
};

// Si el buffer esta lleno espera: la app no manda el siguiente bloque hasta que
// este se confirma, asi la memoria flash marca el ritmo y no se pierde nada.
class AlRecibirDatos : public BLECharacteristicCallbacks {
  void onWrite(BLECharacteristic *c) override {
    String v = c->getValue();
    xStreamBufferSend(entrada, v.c_str(), v.length(), pdMS_TO_TICKS(3000));
  }
};

void iniciarBluetooth() {
  BLEDevice::init(NOMBRE_BLE);
  BLEDevice::setMTU(515);
  server = BLEDevice::createServer();
  server->setCallbacks(new AlConectar());

  BLEService *servicio = server->createService(UUID_SERVICIO);
  servicio->createCharacteristic(UUID_COMANDO, BLECharacteristic::PROPERTY_WRITE)
    ->setCallbacks(new AlRecibirComando());
  servicio->createCharacteristic(UUID_DATOS, BLECharacteristic::PROPERTY_WRITE)
    ->setCallbacks(new AlRecibirDatos());
  estado = servicio->createCharacteristic(UUID_ESTADO, BLECharacteristic::PROPERTY_NOTIFY);
#if defined(CONFIG_BLUEDROID_ENABLED)
  estado->addDescriptor(new BLE2902());
#endif
  servicio->start();

  BLEAdvertising *adv = BLEDevice::getAdvertising();
  adv->addServiceUUID(UUID_SERVICIO);
  adv->setScanResponse(true);
  BLEDevice::startAdvertising();
}

void responder(const String &linea) {
  Serial.println(linea);
  if (!conectado) return;
  String s = linea + "\n";
  for (unsigned int i = 0; i < s.length(); i += 20) {  // 20 bytes entran siempre
    unsigned int n = min(20u, (unsigned int)(s.length() - i));
    estado->setValue((uint8_t *)s.c_str() + i, n);
    estado->notify();
    delay(4);
  }
}

// ---------- Frases en memoria ----------
String ruta(int id) { return "/f" + String(id) + ".snd"; }

bool leerCabecera(const String &archivo, Cabecera &c) {
  File f = LittleFS.open(archivo, "r");
  if (!f) return false;
  bool ok = f.read((uint8_t *)&c, sizeof(c)) == sizeof(c) && memcmp(c.magia, "SND1", 4) == 0
            && c.hz == AUDIO_HZ && c.muestras > 0
            && f.size() >= sizeof(c) + (c.muestras + 1) / 2;
  f.close();
  c.nombre[sizeof(c.nombre) - 1] = 0;
  return ok;
}

// Copia a la memoria las frases de fabrica que este sombrero todavia no recibio. Asi una
// actualizacion suma las nuevas sin pisar ni revivir las que se cambiaron o borraron.
void copiarFrasesDeFabrica() {
  // La 1.1.0 solo guardaba "fabrica" = true, con 4 frases
  int hechas = prefs.getInt("fabricaN", prefs.getBool("fabrica", false) ? 4 : 0);
  for (int i = hechas; i < FABRICA_CANTIDAD; i++) {
    int id = 1;
    while (id <= MAX_FRASES && LittleFS.exists(ruta(id))) id++;
    if (id > MAX_FRASES) return;
    File f = LittleFS.open(TEMPORAL, "w");
    bool ok = f && f.write(FABRICA[i].datos, FABRICA[i].largo) == FABRICA[i].largo;
    if (f) f.close();
    if (!ok || !LittleFS.rename(TEMPORAL, ruta(id))) {
      LittleFS.remove(TEMPORAL);
      Serial.println("ERR sin lugar para las frases de fabrica");
      return;
    }
    prefs.putInt("fabricaN", i + 1);
  }
}

void mandarLista() {
  responder("SPACE " + String((uint32_t)LittleFS.usedBytes()) + " "
            + String((uint32_t)LittleFS.totalBytes()));
  Cabecera c;
  int n = 0;
  for (int id = 1; id <= MAX_FRASES; id++) {
    if (LittleFS.exists(ruta(id)) && leerCabecera(ruta(id), c)) n++;
  }
  responder("LIST " + String(n));
  for (int id = 1; id <= MAX_FRASES; id++) {
    if (LittleFS.exists(ruta(id)) && leerCabecera(ruta(id), c)) {
      responder("PHRASE " + String(id) + " " + c.nombre);
    }
  }
}

// ---------- Motor ----------
void moverMotor(bool si, int porciento = 100) {
  int fuerza = constrain(motor * porciento / 100, 0, 100);
  ledcWrite(PIN_MOTOR, si ? fuerza * 255 / 100 : 0);
}

// Velocidad de la boca en % de la fuerza elegida: mas rapida en los golpes de voz, mas
// lenta en lo suave, y con un toque al azar que cambia cada 120 a 350 ms.
int velocidadBoca(int nivel, bool arranca) {
  static float actual = 100, rapido = 0, lento = 0;
  static int azar = 0;
  static uint32_t cambiaEn = 0, impulsoHasta = 0;
  uint32_t ahora = millis();
  if (arranca) {  // arranca siempre a fuerza completa, para que no se quede clavado
    impulsoHasta = ahora + 60;
    actual = 100;
    if (lento < 1) lento = nivel;
  }
  rapido += (nivel - rapido) * 0.15f;   // ~40 ms
  lento += (nivel - lento) * 0.006f;    // ~1 s
  if ((int32_t)(ahora - cambiaEn) >= 0) {
    azar = random(-30, 16);
    cambiaEn = ahora + random(120, 351);
  }
  int voz = constrain((int)((rapido / max(lento, 1.0f) - 1.0f) * 40), -20, 20);
  float objetivo = 100 + (azar + voz) * variacion / 100.0f;
  actual += (objetivo - actual) * 0.12f;  // sin saltos bruscos
  return (int32_t)(impulsoHasta - ahora) > 0 ? 100 : (int)actual;
}

// La boca se mueve mientras hay voz y para en las pausas
void seguirVoz(int nivel) {
  bool antes = bocaActiva;
  if (nivel > (bocaActiva ? 900 : 1800)) bocaHasta = millis() + 70;
  bocaActiva = moverBoca && (int32_t)(bocaHasta - millis()) > 0;
  int velocidad = bocaActiva ? velocidadBoca(nivel, !antes) : 0;
  moverMotor(bocaActiva, velocidad);
}

// ---------- Audio ----------
const int16_t PASOS[89] = {
  7, 8, 9, 10, 11, 12, 13, 14, 16, 17, 19, 21, 23, 25, 28, 31, 34, 37, 41, 45, 50, 55, 60,
  66, 73, 80, 88, 97, 107, 118, 130, 143, 157, 173, 190, 209, 230, 253, 279, 307, 337, 371,
  408, 449, 494, 544, 598, 658, 724, 796, 876, 963, 1060, 1166, 1282, 1411, 1552, 1707,
  1878, 2066, 2272, 2499, 2749, 3024, 3327, 3660, 4026, 4428, 4871, 5358, 5894, 6484, 7132,
  7845, 8630, 9493, 10442, 11487, 12635, 13899, 15289, 16818, 18500, 20350, 22385, 24623,
  27086, 29794, 32767};
const int8_t SALTOS[8] = {-1, -1, -1, -1, 2, 4, 6, 8};

int16_t decodificar(uint8_t n) {
  int paso = PASOS[adpcmIndice];
  int dif = paso >> 3;
  if (n & 1) dif += paso >> 2;
  if (n & 2) dif += paso >> 1;
  if (n & 4) dif += paso;
  adpcmValor = constrain(adpcmValor + ((n & 8) ? -dif : dif), -32768, 32767);
  adpcmIndice = constrain(adpcmIndice + SALTOS[n & 7], 0, 88);
  return adpcmValor;
}

void callar() {
  if (sonando) sonando.close();
  fraseId = 0;
  bocaActiva = false;
  bocaHasta = millis();
  moverMotor(false);
}

bool empezarFrase(int id) {
  callar();
  Cabecera c;
  if (id < 1 || id > MAX_FRASES || !LittleFS.exists(ruta(id)) || !leerCabecera(ruta(id), c)) {
    return false;
  }
  sonando = LittleFS.open(ruta(id), "r");
  if (!sonando || !sonando.seek(sizeof(Cabecera))) return false;
  adpcmValor = adpcmIndice = 0;
  muestrasFaltan = c.muestras;
  fraseId = id;
  return true;
}

// Un bloque corto (~6 ms), para poder atender comandos mientras habla
void sonarBloque() {
  uint8_t crudo[64];
  int leidos = sonando.read(crudo, sizeof(crudo));
  int16_t buf[256];
  int n = 0;
  int32_t suma = 0;
  for (int i = 0; i < leidos; i++) {
    for (int mitad = 0; mitad < 2 && muestrasFaltan > 0; mitad++) {
      int16_t s = decodificar(mitad ? crudo[i] >> 4 : crudo[i] & 15);
      muestrasFaltan--;
      suma += abs((int)s);
      s = (int32_t)s * volumen / 100;
      buf[n++] = s;  // izquierdo
      buf[n++] = s;  // derecho
    }
  }
  if (n > 0) {
    i2s.write((uint8_t *)buf, n * sizeof(int16_t));
    seguirVoz(suma / (n / 2));
  }
  if (leidos <= 0 || muestrasFaltan == 0) {
    callar();
    int16_t silencio[256] = {0};
    for (int i = 0; i < 24; i++) i2s.write((uint8_t *)silencio, sizeof(silencio));
    responder("IDLE");
  }
}

// ---------- Subidas ----------
void cancelarSubida() {
  if (subida == NADA) return;
  if (subida == SUBIDA_FRASE) {
    if (subidaArchivo) subidaArchivo.close();
    LittleFS.remove(TEMPORAL);
  } else {
    Update.abort();
  }
  mbedtls_sha256_free(&sha);
  subida = NADA;
}

void empezarSubida(int tipo, int id, uint32_t total, const String &hash) {
  cancelarSubida();
  callar();
  pruebaMotorHasta = 0;
  if (total == 0 || hash.length() != 64) {
    responder("ERR bad upload");
    return;
  }
  if (tipo == SUBIDA_FRASE) {
    if (id == 0) {
      for (id = 1; id <= MAX_FRASES && LittleFS.exists(ruta(id)); id++) {}
    }
    // La version anterior se conserva hasta validar la nueva: tienen que entrar las dos
    if (id < 1 || id > MAX_FRASES
        || total + 16384 > LittleFS.totalBytes() - LittleFS.usedBytes()) {
      responder("ERR no space");
      return;
    }
    subidaArchivo = LittleFS.open(TEMPORAL, "w");
    if (!subidaArchivo) {
      responder("ERR storage");
      return;
    }
  } else if (!Update.begin(total)) {
    responder("ERR firmware too big");
    return;
  }
  mbedtls_sha256_init(&sha);
  mbedtls_sha256_starts(&sha, 0);
  xStreamBufferReset(entrada);
  subida = tipo;
  subidaId = id;
  subidaTotal = total;
  subidaRecibido = 0;
  subidaFallo = false;
  subidaHash = hash;
  subidaHash.toLowerCase();
  subidaUltimo = millis();
  mtu = conectado ? server->getPeerMTU(server->getConnId()) : 23;
  responder("SEND " + String(constrain((int)mtu - 3, 20, 500)));
}

void recibirDatos() {
  static uint8_t bloque[1024];
  size_t n;
  while ((n = xStreamBufferReceive(entrada, bloque, sizeof(bloque), 0)) > 0) {
    if (subida == NADA) continue;  // sobras de una subida cancelada
    subidaUltimo = millis();
    subidaRecibido += n;
    if (subidaFallo || subidaRecibido > subidaTotal) {
      subidaFallo = true;
      continue;
    }
    mbedtls_sha256_update(&sha, bloque, n);
    size_t escrito = subida == SUBIDA_FRASE ? subidaArchivo.write(bloque, n)
                                            : Update.write(bloque, n);
    if (escrito != n) subidaFallo = true;
  }
}

void terminarSubida() {
  if (subida == NADA) {
    responder("ERR no upload");
    return;
  }
  recibirDatos();
  uint8_t h[32];
  mbedtls_sha256_finish(&sha, h);
  char hex[65];
  for (int i = 0; i < 32; i++) sprintf(hex + i * 2, "%02x", h[i]);
  if (subidaFallo || subidaRecibido != subidaTotal || subidaHash != hex) {
    cancelarSubida();
    responder("ERR corrupt upload");
    return;
  }

  if (subida == SUBIDA_FRASE) {
    subidaArchivo.close();
    Cabecera c;
    bool ok = leerCabecera(TEMPORAL, c) && LittleFS.rename(TEMPORAL, ruta(subidaId));
    cancelarSubida();
    if (!ok) {
      responder("ERR bad sound");
      return;
    }
    responder("SAVED " + String(subidaId));
    mandarLista();
  } else {
    bool ok = Update.end();  // valida la imagen y recien ahi la deja como activa
    if (!ok) {
      cancelarSubida();
      responder("ERR bad firmware");
      return;
    }
    mbedtls_sha256_free(&sha);
    subida = NADA;
    responder("UPDATED");
    delay(800);
    ESP.restart();
  }
}

// ---------- Comandos ----------
void guardarDespues() {
  ajustesSinGuardar = true;
  ajustesCambio = millis();
}

// Saca la primera palabra de s y la devuelve
String palabra(String &s) {
  s.trim();
  int e = s.indexOf(' ');
  String p = e < 0 ? s : s.substring(0, e);
  s = e < 0 ? String() : s.substring(e + 1);
  return p;
}

void atender(const char *cmd) {
  String resto(cmd);
  String verbo = palabra(resto);
  if (verbo.length() == 0) return;
  verbo.toUpperCase();

  if (verbo == "HELLO") {
    responder("HELLO SortingHat " VERSION);
    responder("VOL " + String(volumen));
    responder("MOTOR " + String(motor));
    responder("VARY " + String(variacion));
    responder("MOUTH " + String(moverBoca ? 1 : 0));
    mandarLista();
    responder("BUTTON " + nombreAccion());
    responder(fraseId ? "PLAYING " + String(fraseId) : String("IDLE"));
  } else if (verbo == "LIST") {
    mandarLista();
  } else if (verbo == "DONE") {
    terminarSubida();
  } else if (verbo == "ABORT") {
    cancelarSubida();
    responder("ABORTED");
  } else if (verbo == "PUT") {
    int id = palabra(resto).toInt();
    uint32_t total = palabra(resto).toInt();
    empezarSubida(SUBIDA_FRASE, id, total, palabra(resto));
  } else if (verbo == "FW") {
    uint32_t total = palabra(resto).toInt();
    empezarSubida(SUBIDA_FIRMWARE, 0, total, palabra(resto));
  } else if (subida != NADA) {
    responder("ERR busy");
  } else if (verbo == "PLAY") {
    int id = palabra(resto).toInt();
    pruebaMotorHasta = 0;
    responder(empezarFrase(id) ? "PLAYING " + String(id) : String("ERR bad phrase"));
  } else if (verbo == "STOP") {
    callar();
    responder("IDLE");
  } else if (verbo == "VOL" || verbo == "MOTOR" || verbo == "VARY") {
    String n = palabra(resto);
    if (n.length() == 0 || !isDigit(n[0])) {
      responder("ERR bad number");
      return;
    }
    int &ajuste = verbo == "VOL" ? volumen : verbo == "MOTOR" ? motor : variacion;
    ajuste = constrain((int)n.toInt(), 0, 100);
    guardarDespues();
    responder(verbo + " " + String(ajuste));
  } else if (verbo == "MOUTH") {
    String n = palabra(resto);
    if (n != "0" && n != "1") {
      responder("ERR bad number");
      return;
    }
    moverBoca = n == "1";
    guardarDespues();
    responder("MOUTH " + n);
  } else if (verbo == "BUTTON") {
    String a = palabra(resto);
    a.toUpperCase();
    int id = a.toInt();
    if (a == "HOUSE") accionBoton = BOTON_CASA;
    else if (a == "RANDOM") accionBoton = BOTON_AZAR;
    else if (a == "OFF") accionBoton = BOTON_NADA;
    else if (id >= 1 && id <= MAX_FRASES && LittleFS.exists(ruta(id))) accionBoton = id;
    else {
      responder("ERR bad phrase");
      return;
    }
    guardarDespues();
    responder("BUTTON " + nombreAccion());
  } else if (verbo == "TESTMOTOR") {
    callar();
    pruebaMotorHasta = millis() + 1000;
    moverMotor(true);
  } else if (verbo == "DEL") {
    int id = palabra(resto).toInt();
    callar();
    if (id < 1 || !LittleFS.remove(ruta(id))) {
      responder("ERR bad phrase");
      return;
    }
    if (accionBoton == id) {  // el boton no puede quedar apuntando a una frase borrada
      accionBoton = BOTON_CASA;
      guardarDespues();
    }
    mandarLista();
    responder("BUTTON " + nombreAccion());
  } else if (verbo == "NAME") {
    int id = palabra(resto).toInt();
    resto.trim();
    Cabecera c;
    callar();
    if (id < 1 || resto.length() == 0 || !LittleFS.exists(ruta(id))
        || !leerCabecera(ruta(id), c)) {
      responder("ERR bad name");
      return;
    }
    memset(c.nombre, 0, sizeof(c.nombre));
    strncpy(c.nombre, resto.c_str(), sizeof(c.nombre) - 1);
    File f = LittleFS.open(ruta(id), "r+");
    bool ok = f && f.write((uint8_t *)&c, sizeof(c)) == sizeof(c);
    if (f) f.close();
    if (!ok) {
      responder("ERR storage");
      return;
    }
    mandarLista();
  } else {
    responder("ERR unknown command");
  }
}

// ---------- Boton del sombrero ----------
String nombreAccion() {
  if (accionBoton == BOTON_CASA) return "HOUSE";
  if (accionBoton == BOTON_AZAR) return "RANDOM";
  if (accionBoton == BOTON_NADA) return "OFF";
  return String(accionBoton);
}

const char *const CASAS[4] = {"gryffindor", "hufflepuff", "ravenclaw", "slytherin"};

// Una de las cuatro casas, todas con la misma chance y sin repetir la anterior.
// Si una casa tiene version "(es)" usa esa; si no, la que haya.
int casaAlAzar() {
  static int ultima = -1;
  int ids[4] = {0, 0, 0, 0};
  Cabecera c;
  for (int id = 1; id <= MAX_FRASES; id++) {
    if (!LittleFS.exists(ruta(id)) || !leerCabecera(ruta(id), c)) continue;
    String n(c.nombre);
    n.toLowerCase();
    for (int k = 0; k < 4; k++) {
      if (n.indexOf(CASAS[k]) >= 0 && (ids[k] == 0 || n.indexOf("(es)") >= 0)) ids[k] = id;
    }
  }
  int opciones[4];
  int n = 0;
  for (int k = 0; k < 4; k++) {
    if (ids[k] && k != ultima) opciones[n++] = k;
  }
  if (n > 0) ultima = opciones[esp_random() % n];
  return ultima < 0 ? 0 : ids[ultima];
}

// Cualquier frase, sin repetir la anterior salvo que sea la unica
int fraseAlAzar() {
  static int ultima = 0;
  int ids[MAX_FRASES];
  int n = 0;
  bool estaUltima = false;
  Cabecera c;
  for (int id = 1; id <= MAX_FRASES; id++) {
    if (!LittleFS.exists(ruta(id)) || !leerCabecera(ruta(id), c)) continue;
    if (id == ultima) estaUltima = true;
    else ids[n++] = id;
  }
  if (n > 0) ultima = ids[esp_random() % n];
  else if (!estaUltima) ultima = 0;
  return ultima;
}

void alApretarBoton() {
  Serial.println("Boton presionado");
  responder("PRESSED");
  if (subida != NADA || accionBoton == BOTON_NADA) return;
  if (fraseId) {  // apretarlo mientras habla lo calla
    callar();
    responder("IDLE");
    return;
  }
  int id = accionBoton > 0 ? accionBoton
           : accionBoton == BOTON_CASA ? casaAlAzar() : fraseAlAzar();
  pruebaMotorHasta = 0;
  responder(empezarFrase(id) ? "PLAYING " + String(id) : String("ERR bad phrase"));
}

// El boton es de goma conductiva (unos 10k apretado): con la resistencia interna de
// ~45k el pin baja a ~0.6 V, que se lee como apretado. Tiene que estar firme 30 ms.
void leerBoton() {
  static bool estable = false, anterior = false;
  static uint32_t cambio = 0;
  bool apretado = digitalRead(PIN_BOTON) == LOW;
  if (apretado != anterior) {
    anterior = apretado;
    cambio = millis();
  } else if (apretado != estable && millis() - cambio >= 30) {
    estable = apretado;
    if (estable) alApretarBoton();
  }
}

// ---------- Programa ----------
void leerSerie() {
  static char linea[MAX_COMANDO];
  static int n = 0;
  while (Serial.available()) {
    char c = Serial.read();
    if (c == '\n' || c == '\r') {
      if (n > 0) encolar(linea, n);
      n = 0;
    } else if (n < MAX_COMANDO - 1) {
      linea[n++] = c;
    }
  }
}

// Si un firmware nuevo se cuelga antes de llegar aca, el arranque siguiente vuelve
// solo al anterior (ver rollback.c)
void confirmarFirmware() {
  if (firmwareConfirmado || millis() < 5000) return;
  firmwareConfirmado = true;
  esp_ota_mark_app_valid_cancel_rollback();
}

void setup() {
  ledcAttach(PIN_MOTOR, 20000, 8);  // 20 kHz: no se oye
  ledcWrite(PIN_MOTOR, 0);
  pinMode(PIN_BOTON, INPUT_PULLUP);

  Serial.begin(115200);
  cola = xQueueCreate(16, MAX_COMANDO);
  entrada = xStreamBufferCreate(16384, 1);

  prefs.begin("sombrero", false);
  volumen = constrain((int)prefs.getInt("vol", volumen), 0, 100);
  motor = constrain((int)prefs.getInt("motor", motor), 0, 100);
  variacion = constrain((int)prefs.getInt("varia", variacion), 0, 100);
  moverBoca = prefs.getInt("boca", 1) != 0;
  accionBoton = prefs.getInt("boton", BOTON_CASA);

  if (!LittleFS.begin(true)) Serial.println("ERR LittleFS");
  LittleFS.remove(TEMPORAL);
  copiarFrasesDeFabrica();

  i2s.setPins(PIN_BCLK, PIN_LRC, PIN_DIN);
  if (!i2s.begin(I2S_MODE_STD, AUDIO_HZ, I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO)) {
    Serial.println("ERR I2S");
  }
  iniciarBluetooth();
  Serial.printf("%s listo. Bluetooth: %s\n", MARCA, NOMBRE_BLE);
}

void loop() {
  leerSerie();
  leerBoton();
  recibirDatos();

  char cmd[MAX_COMANDO];
  while (xQueueReceive(cola, cmd, 0)) atender(cmd);

  if (fraseId) {
    sonarBloque();
  } else {
    delay(2);
  }

  if (pruebaMotorHasta && (int32_t)(millis() - pruebaMotorHasta) >= 0) {
    pruebaMotorHasta = 0;
    moverMotor(false);
  }

  // Se fue la app: cancelar lo que quedo a medias y volver a ser visible
  if (reanunciar) {
    reanunciar = false;
    cancelarSubida();
    delay(200);
    BLEDevice::startAdvertising();
  }
  if (subida != NADA && millis() - subidaUltimo > 20000) {
    cancelarSubida();
    responder("ERR timeout");
  }

  // Guarda recien cuando el control deja de moverse, para no gastar la flash
  if (ajustesSinGuardar && !fraseId && subida == NADA && millis() - ajustesCambio > 1500) {
    ajustesSinGuardar = false;
    prefs.putInt("vol", volumen);
    prefs.putInt("motor", motor);
    prefs.putInt("varia", variacion);
    prefs.putInt("boca", moverBoca ? 1 : 0);
    prefs.putInt("boton", accionBoton);
  }
  confirmarFirmware();
}
