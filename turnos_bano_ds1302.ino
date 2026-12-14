/*
 * Lista de turnos para el baño durante una prueba
 * ESP32 + RFID RC522 + LED RGB + pulsador + RTC DS1302
 *
 * Librerías necesarias (Gestor de bibliotecas):
 *   - "MFRC522" de GithubCommunity / miguelbalboa
 *   - "Rtc" de Makuna (incluye ThreeWire y RtcDS1302)
 *
 * CONEXIONES RC522 -> ESP32
 *   SDA (SS) -> GPIO 5
 *   SCK      -> GPIO 18
 *   MOSI     -> GPIO 23
 *   MISO     -> GPIO 19
 *   RST      -> GPIO 22
 *   3.3V     -> 3V3   (NO usar 5V)
 *   GND      -> GND
 *
 * LED RGB (con resistencia de 220 ohm en cada pata de color)
 *   Rojo  -> GPIO 25
 *   Verde -> GPIO 26
 *   Azul  -> GPIO 27
 *   Común -> GND (cátodo común) o 3V3 (ánodo común)
 *
 * PULSADOR (sin resistencia externa, usa INPUT_PULLUP)
 *   Un pin -> GPIO 4
 *   Otro   -> GND
 *
 * RTC DS1302
 *   VCC -> 3V3
 *   GND -> GND
 *   CLK -> GPIO 32
 *   DAT -> GPIO 33
 *   RST (CE) -> GPIO 13
 *
 * LÓGICA
 *   VERDE : baño libre y nadie en la lista
 *   ROJO  : baño ocupado
 *   AZUL  : baño libre, pero hay alguien esperando (le toca al primero de la lista)
 *
 * PULSADOR (pasa al siguiente estado)
 *   ROJO + botón : se da por vuelto a quien estaba en el baño (queda registrado "botón")
 *   AZUL + botón : el primero de la lista se fue sin marcar, se saca de la lista
 *   VERDE + botón: no hace nada
 *
 * COMANDOS POR MONITOR SERIE (115200 baudios, enviar con Enter)
 *   R            -> imprime el registro completo de salidas con duraciones
 *   H HH:MM:SS   -> ajusta la hora del RTC (ej: H 14:35:00)
 */

#include <SPI.h>
#include <MFRC522.h>
#include <ThreeWire.h>
#include <RtcDS1302.h>

// ---------- Pines ----------
#define SS_PIN     5
#define RST_PIN    22
#define LED_R      25
#define LED_G      26
#define LED_B      27
#define BOTON_PIN  4
#define DS_CLK     32
#define DS_DAT     33
#define DS_RST     13

// true = cátodo común (pata común a GND), false = ánodo común (pata común a 3V3)
#define CATODO_COMUN true

// ---------- Configuración ----------
#define MAX_COLA 30
#define MAX_REG  100          // máximo de salidas guardadas en RAM
#define ANTIREBOTE_MS 1500    // tiempo mínimo entre lecturas de tarjeta
#define ANTIREBOTE_BOTON_MS 300

MFRC522 rfid(SS_PIN, RST_PIN);
ThreeWire wireRtc(DS_DAT, DS_CLK, DS_RST);   // IO, SCLK, CE
RtcDS1302<ThreeWire> Rtc(wireRtc);

enum Estado { LIBRE, OCUPADO, ESPERANDO };
Estado estado = LIBRE;

String cola[MAX_COLA];
int tamCola = 0;
String enBano = "";           // UID de quien está en el baño
uint32_t entradaSeg = 0;      // momento en que entró (segundos del RTC)
unsigned long ultimaLectura = 0;
unsigned long ultimoBoton = 0;

// ---------- Registro de salidas ----------
struct Registro {
  String nombre;
  uint32_t entrada;    // segundos del RTC; 0 si no se conoce
  uint32_t salida;     // segundos del RTC; 0 si no se conoce
  int32_t duracion;    // segundos; -1 si no se conoce
  bool porBoton;       // true si se cerró con el pulsador
};

Registro registro[MAX_REG];
int numReg = 0;

// ---------- Tabla de alumnos ----------
// Reemplaza estos UID y nombres por los de tus tarjetas.
// Para conocer el UID de una tarjeta, pásala por el lector y mira el monitor serie.
struct Alumno {
  const char* uid;
  const char* nombre;
};

Alumno alumnos[] = 
{ {"230FE20E", "Amaro Murúa"},
  {"A3121B0E", "Lukas Ruz"},
  {"4C923464", "Cristobal Valdes"},
  {"6318C61C", "Osvaldo Opazo"} 
};

const int NUM_ALUMNOS = sizeof(alumnos) / sizeof(alumnos[0]);

// Devuelve el nombre asociado al UID; si no está registrado, devuelve el UID
String nombreDe(const String &uid) {
  for (int i = 0; i < NUM_ALUMNOS; i++) {
    if (uid == alumnos[i].uid) return String(alumnos[i].nombre);
  }
  return uid;
}

// ---------- RTC ----------
uint32_t ahoraSeg() {
  return Rtc.GetDateTime().TotalSeconds();
}

String formatoHora(const RtcDateTime &t) {
  char b[9];
  snprintf(b, sizeof(b), "%02u:%02u:%02u", t.Hour(), t.Minute(), t.Second());
  return String(b);
}

String formatoDuracion(uint32_t seg) {
  char b[24];
  snprintf(b, sizeof(b), "%lu min %02lu s", (unsigned long)(seg / 60), (unsigned long)(seg % 60));
  return String(b);
}

void iniciarRTC() {
  Rtc.Begin();
  RtcDateTime compilado(__DATE__, __TIME__);

  if (Rtc.GetIsWriteProtected()) Rtc.SetIsWriteProtected(false);

  // Sin pila, el DS1302 queda detenido cada vez que se corta la energía
  if (!Rtc.GetIsRunning()) {
    Rtc.SetIsRunning(true);
    Rtc.SetDateTime(compilado);
    Serial.println("RTC sin hora valida: ajustado a la hora de compilacion.");
    Serial.println("Corrigela con el comando:  H HH:MM:SS");
  }

  Serial.print("Hora del RTC: ");
  Serial.println(formatoHora(Rtc.GetDateTime()));
}

// ---------- LED ----------
void escribirPin(int pin, bool encendido) {
  digitalWrite(pin, CATODO_COMUN ? encendido : !encendido);
}

void setColor(bool r, bool g, bool b) {
  escribirPin(LED_R, r);
  escribirPin(LED_G, g);
  escribirPin(LED_B, b);
}

void actualizarLED() {
  switch (estado) {
    case LIBRE:     setColor(false, true, false); break;  // verde
    case OCUPADO:   setColor(true, false, false); break;  // rojo
    case ESPERANDO: setColor(false, false, true); break;  // azul
  }
}

// Parpadeo breve para confirmar lectura
void confirmar() {
  setColor(false, false, false);
  delay(120);
  actualizarLED();
}

// ---------- Cola ----------
int buscarEnCola(const String &uid) {
  for (int i = 0; i < tamCola; i++) if (cola[i] == uid) return i;
  return -1;
}

bool agregarACola(const String &uid) {
  if (tamCola >= MAX_COLA) return false;
  cola[tamCola++] = uid;
  return true;
}

String sacarPrimero() {
  String primero = cola[0];
  for (int i = 1; i < tamCola; i++) cola[i - 1] = cola[i];
  tamCola--;
  return primero;
}

void imprimirCola() {
  Serial.println("----------------------------");
  Serial.print("En el baño: ");
  Serial.println(enBano == "" ? "nadie" : nombreDe(enBano));
  Serial.print("Lista de espera (");
  Serial.print(tamCola);
  Serial.println("):");
  for (int i = 0; i < tamCola; i++) {
    Serial.print("  ");
    Serial.print(i + 1);
    Serial.print(". ");
    Serial.println(nombreDe(cola[i]));
  }
  Serial.println("----------------------------");
}

// ---------- Registro ----------
void guardarRegistro(const String &nombre, uint32_t entrada, uint32_t salida, int32_t duracion, bool porBoton) {
  if (numReg < MAX_REG) {
    registro[numReg].nombre = nombre;
    registro[numReg].entrada = entrada;
    registro[numReg].salida = salida;
    registro[numReg].duracion = duracion;
    registro[numReg].porBoton = porBoton;
    numReg++;
  } else {
    Serial.println("(!) Registro en RAM lleno, esta salida no se guardo");
  }

  Serial.print("-> REGISTRO: " + nombre + " | ");
  Serial.print("entrada: ");
  Serial.print(entrada ? formatoHora(RtcDateTime(entrada)) : String("--:--:--"));
  Serial.print(" | salida: ");
  Serial.print(salida ? formatoHora(RtcDateTime(salida)) : String("--:--:--"));
  Serial.print(" | ");
  if (duracion >= 0) {
    Serial.print("duracion: " + formatoDuracion(duracion));
  } else {
    Serial.print("duracion: sin dato");
  }
  if (porBoton) Serial.print(" (cerrado con boton)");
  Serial.println();
}

void imprimirRegistro() {
  Serial.println("======== REGISTRO DE SALIDAS ========");
  uint32_t total = 0;
  int conDuracion = 0;

  for (int i = 0; i < numReg; i++) {
    Serial.print(i + 1);
    Serial.print(". ");
    Serial.print(registro[i].nombre);
    Serial.print(" | entrada: ");
    if (registro[i].entrada) Serial.print(formatoHora(RtcDateTime(registro[i].entrada)));
    else Serial.print("--:--:--");
    Serial.print(" | salida: ");
    if (registro[i].salida) Serial.print(formatoHora(RtcDateTime(registro[i].salida)));
    else Serial.print("--:--:--");
    Serial.print(" | duracion: ");
    if (registro[i].duracion >= 0) {
      Serial.print(formatoDuracion(registro[i].duracion));
      total += registro[i].duracion;
      conDuracion++;
    } else {
      Serial.print("sin dato");
    }
    if (registro[i].porBoton) Serial.print(" (boton)");
    Serial.println();
  }

  Serial.print("Salidas registradas: ");
  Serial.println(numReg);
  if (conDuracion > 0) {
    Serial.print("Duracion promedio: ");
    Serial.println(formatoDuracion(total / conDuracion));
  }
  Serial.println("=====================================");
}

// ---------- Lectura ----------
String leerUID() {
  String uid = "";
  for (byte i = 0; i < rfid.uid.size; i++) {
    if (rfid.uid.uidByte[i] < 0x10) uid += "0";
    uid += String(rfid.uid.uidByte[i], HEX);
  }
  uid.toUpperCase();
  return uid;
}

// ---------- Cierre de la salida actual ----------
// Registra la duración de quien estaba en el baño y pasa al siguiente estado
void cerrarSalida(bool porBoton) {
  uint32_t salidaSeg = ahoraSeg();
  int32_t dur = (int32_t)(salidaSeg - entradaSeg);
  if (dur < 0) dur = -1;   // por si se cambió la hora del RTC durante la salida

  guardarRegistro(nombreDe(enBano), entradaSeg, salidaSeg, dur, porBoton);

  enBano = "";
  entradaSeg = 0;
  estado = (tamCola > 0) ? ESPERANDO : LIBRE;
  if (estado == ESPERANDO) {
    Serial.println("-> Sigue: " + nombreDe(cola[0]));
  }
}

void iniciarSalida(const String &uid) {
  enBano = uid;
  entradaSeg = ahoraSeg();
  estado = OCUPADO;
}

// ---------- Lógica principal ----------
void procesarTarjeta(const String &uid) {
  Serial.print("Tarjeta: ");
  Serial.print(nombreDe(uid));
  Serial.print(" (");
  Serial.print(uid);
  Serial.println(")");

  switch (estado) {

    case LIBRE:
      // Baño libre y lista vacía: entra directo
      iniciarSalida(uid);
      Serial.println("-> Entró al baño: " + nombreDe(uid) + " a las " + formatoHora(Rtc.GetDateTime()));
      break;

    case OCUPADO:
      if (uid == enBano) {
        // Quien estaba en el baño volvió
        Serial.println("-> Volvió del baño: " + nombreDe(uid));
        cerrarSalida(false);
      } else if (buscarEnCola(uid) >= 0) {
        Serial.println("-> " + nombreDe(uid) + " ya está en la lista");
      } else if (agregarACola(uid)) {
        Serial.print("-> " + nombreDe(uid) + " anotado en la lista, posición ");
        Serial.println(tamCola);
      } else {
        Serial.println("-> Lista llena");
      }
      break;

    case ESPERANDO:
      if (uid == cola[0]) {
        // Le toca: entra al baño
        sacarPrimero();
        iniciarSalida(uid);
        Serial.println("-> Entró al baño (turno de la lista): " + nombreDe(uid) + " a las " + formatoHora(Rtc.GetDateTime()));
      } else if (buscarEnCola(uid) >= 0) {
        Serial.println("-> " + nombreDe(uid) + ": aún no es tu turno");
      } else if (agregarACola(uid)) {
        Serial.print("-> " + nombreDe(uid) + " anotado en la lista, posición ");
        Serial.println(tamCola);
      } else {
        Serial.println("-> Lista llena");
      }
      break;
  }

  imprimirCola();
  confirmar();
}

// Botón: pasa al siguiente estado si alguien olvidó marcar
void procesarBoton() {
  switch (estado) {

    case OCUPADO:
      Serial.println("-> [BOTON] Se da por vuelto: " + nombreDe(enBano));
      cerrarSalida(true);
      break;

        case ESPERANDO: {
      // El primero de la lista entra al baño: pasa a rojo y empieza a contar
      String primero = sacarPrimero();
      Serial.println("-> [BOTON] Entra al baño: " + nombreDe(primero));
      iniciarSalida(primero);
      break;
    }

    case LIBRE:
      return;  // no hay nada que liberar
  }

  imprimirCola();
  confirmar();
}

// ---------- Comandos por monitor serie ----------
void procesarSerial() {
  if (!Serial.available()) return;

  String s = Serial.readStringUntil('\n');
  s.trim();
  if (s.length() == 0) return;

  if (s.equalsIgnoreCase("R")) {
    imprimirRegistro();
  } else if (s.charAt(0) == 'H' || s.charAt(0) == 'h') {
    int h, m, sec;
    if (sscanf(s.c_str() + 1, "%d:%d:%d", &h, &m, &sec) == 3 &&
        h >= 0 && h < 24 && m >= 0 && m < 60 && sec >= 0 && sec < 60) {
      RtcDateTime n = Rtc.GetDateTime();
      Rtc.SetDateTime(RtcDateTime(n.Year(), n.Month(), n.Day(), h, m, sec));
      Serial.println("Hora ajustada: " + formatoHora(Rtc.GetDateTime()));
      Serial.println("(No cambies la hora mientras alguien está en el baño: se falsea su duración)");
    } else {
      Serial.println("Formato invalido. Usa:  H HH:MM:SS");
    }
  } else {
    Serial.println("Comandos: R (registro), H HH:MM:SS (ajustar hora)");
  }
}

void setup() {
  Serial.begin(115200);
  Serial.setTimeout(100);

  pinMode(LED_R, OUTPUT);
  pinMode(LED_G, OUTPUT);
  pinMode(LED_B, OUTPUT);
  pinMode(BOTON_PIN, INPUT_PULLUP);
  actualizarLED();

  iniciarRTC();

  SPI.begin(18, 19, 23, SS_PIN);  // SCK, MISO, MOSI, SS
  rfid.PCD_Init();
  Serial.println("Sistema listo. Pase una tarjeta.");
  Serial.println("Comandos: R (registro), H HH:MM:SS (ajustar hora)");
}

void loop() {
  procesarSerial();

  // Botón de rescate
  if (digitalRead(BOTON_PIN) == LOW && millis() - ultimoBoton > ANTIREBOTE_BOTON_MS) {
    ultimoBoton = millis();
    procesarBoton();
  }

  if (!rfid.PICC_IsNewCardPresent() || !rfid.PICC_ReadCardSerial()) return;

  if (millis() - ultimaLectura > ANTIREBOTE_MS) {
    ultimaLectura = millis();
    procesarTarjeta(leerUID());
  }

  rfid.PICC_HaltA();
  rfid.PCD_StopCrypto1();
}
