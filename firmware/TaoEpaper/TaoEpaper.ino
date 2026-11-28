#include <Arduino.h>
#include <SPI.h>
#include <bb_epaper.h>
#include <Fonts/Lora_10.h>
#include <driver/gpio.h>
#include <driver/rtc_io.h>
#include <esp_sleep.h>
#include <esp_random.h>
#include <time.h>
#include "poems.h"

constexpr gpio_num_t PWR = GPIO_NUM_18;
constexpr gpio_num_t BATERIA_PWR = GPIO_NUM_17;
constexpr gpio_num_t AUDIO_PWR = GPIO_NUM_42;
constexpr gpio_num_t PANTALLA_PWR = GPIO_NUM_6;
constexpr int PANTALLA_BUSY = 8;
constexpr int PANTALLA_RST = 9;
constexpr int PANTALLA_CS = 11;

constexpr uint32_t INTERVALO = 60 * 60;
constexpr int MARGEN = 9;
constexpr int ANCHO_TEXTO = 200 - 2 * MARGEN;
constexpr int PRIMERA_LINEA = 48;
constexpr int ULTIMA_LINEA = 179;
constexpr int INTERLINEADO = 21;

enum Parte : uint8_t { TITULO, VERSOS, ROTULO_NOTAS, NOTAS, FIN };

struct Cursor {
  uint16_t posicion;
  Parte parte;
};

enum class Gesto : uint8_t { Nada, Simple, Doble, Largo };
enum class Refresco : uint8_t { Completo, SinInicio, Incompleto };

struct Lectura {
  time_t vence;
  unsigned poema;
  unsigned pagina;
  Cursor actual;
  Cursor siguiente;
  bool despertarAlSoltar;
  bool portada;
};

BBEPAPER epd;
RTC_DATA_ATTR Lectura lectura = {0, 0, 0, {0, TITULO}, {0, TITULO}, false, false};


// 道德經, rasterizado con Noto Serif CJK TC.
constexpr uint64_t TAO[] = {
  0x0000000000000000ULL, 0x0000000302008000ULL, 0x1FF980230600C418ULL,
  0x0000C07FFB004C30ULL, 0x0DB040010183FF20ULL, 0x0492602100801800ULL,
  0x024B203FF641087CULL, 0x0201F0249201FE20ULL, 0x0648B02493010210ULL,
  0x0C90C02493010218ULL, 0x09B2403FF381FEF8ULL, 0x0002202003410240ULL,
  0x0FFFF07FFB01FE40ULL, 0x0082100103010260ULL, 0x0082203243010220ULL,
  0x0086A0625B01FE30ULL, 0x0084A0404B000230ULL, 0x1880B0484F0001C8ULL,
  0x1FFC101FC307FF04ULL, 0x0000000001000000ULL, 0x0000000000000000ULL,
};

const char *leerLinea(const char *texto, char (&linea)[64], int ancho) {
  const char *cursor = texto;
  const char *corte = nullptr;
  size_t bytes = 0;
  size_t bytesAlCorte = 0;

  while (*cursor && *cursor != '\n' && *cursor != '\r') {
    const char *siguiente = cursor + 1;
    while ((static_cast<uint8_t>(*siguiente) & 0xc0) == 0x80) ++siguiente;

    size_t largo = siguiente - cursor;
    const char *letra = cursor;
    if (largo > 3) {
      letra = "?";
      largo = 1;
    }
    if (bytes + largo >= sizeof(linea)) break;

    memcpy(linea + bytes, letra, largo);
    linea[bytes + largo] = '\0';
    BB_RECT caja{};
    epd.getStringBox(linea, &caja);
    if (caja.w > ancho && bytes > 0) break;

    if (*cursor == ' ' && bytes > 0) {
      corte = siguiente;
      bytesAlCorte = bytes;
    }
    bytes += largo;
    cursor = siguiente;
  }

  if (*cursor && *cursor != '\n' && *cursor != '\r') {
    if (*cursor != ' ' && corte) {
      cursor = corte;
      bytes = bytesAlCorte;
    }
    while (*cursor == ' ') ++cursor;
  }
  if (*cursor == '\r') ++cursor;
  if (*cursor == '\n') ++cursor;

  linea[bytes] = '\0';
  return cursor;
}

void sombrearNota(int base) {
  for (int y = base - 15; y < base - 15 + INTERLINEADO; y += 2) {
    for (int x = 8 + ((y & 2) ? 2 : 0); x < 192; x += 4) {
      epd.drawPixel(x, y, BBEP_BLACK);
    }
  }
}

int colorTitulo(uint8_t) {
  return BBEP_RED;
}

void dibujarConContorno(const char *texto, int x, int y, int color) {
  epd.setTextColor(BBEP_BLACK);
  for (int dy = -1; dy <= 1; ++dy) {
    for (int dx = -1; dx <= 1; ++dx) {
      epd.drawString(texto, x + dx, y + dy);
    }
  }
  epd.setTextColor(color);
  epd.drawString(texto, x, y);
}

Cursor dibujarPagina(unsigned indice, unsigned pagina, Cursor cursor) {
  const Poem &poema = POEMS[indice];
  epd.fillScreen(BBEP_WHITE);

  for (unsigned y = 0; y < sizeof(TAO) / sizeof(TAO[0]); ++y) {
    for (int x = 0; x < 63; ++x) {
      if ((TAO[y] >> x) & 1ULL) epd.drawPixel(MARGEN + x, 6 + y, BBEP_BLACK);
    }
  }

  epd.setFont(Lora_10);
  epd.setTextColor(BBEP_BLACK);
  char numero[24];
  snprintf(numero, sizeof(numero), "%02u / %02u", unsigned(poema.number), pagina);
  BB_RECT caja{};
  epd.getStringBox(numero, &caja);
  epd.drawString(numero, 200 - MARGEN - caja.w, 23);
  epd.drawLine(MARGEN, 30, 199 - MARGEN, 30, BBEP_BLACK);

  int y = PRIMERA_LINEA;
  while (cursor.parte != FIN && y <= ULTIMA_LINEA) {
    if (cursor.parte == ROTULO_NOTAS) {
      if (y + INTERLINEADO > ULTIMA_LINEA) break;
      sombrearNota(y);
      epd.drawString("NOTAS", MARGEN + 5, y);
      y += INTERLINEADO;
      cursor.parte = NOTAS;
      continue;
    }

    const Parte parte = cursor.parte;
    const char *inicio = parte == TITULO ? poema.title :
                         parte == VERSOS ? poema.body : poema.note;
    const char *texto = inicio + cursor.posicion;
    const bool continuacion = parte == VERSOS && cursor.posicion &&
                              texto[-1] != '\n' && texto[-1] != '\r';
    const int margenNota = parte == NOTAS ? 5 : 0;
    const int sangria = continuacion ? 6 : margenNota;
    char linea[64];
    const char *resto = leerLinea(texto, linea, ANCHO_TEXTO - sangria - margenNota);

    if (linea[0] || y != PRIMERA_LINEA) {
      if (parte == NOTAS) sombrearNota(y);
      if (linea[0]) {
        const int x = MARGEN + sangria;
        const int tinta = parte == TITULO ? colorTitulo(poema.number) : BBEP_BLACK;
        if (tinta == BBEP_YELLOW || tinta == BBEP_WHITE) {
          dibujarConContorno(linea, x, y, tinta);
        } else {
          epd.setTextColor(tinta);
          epd.drawString(linea, x, y);
        }
        epd.setTextColor(BBEP_BLACK);
      }
      y += INTERLINEADO;
    }

    if (*resto) {
      cursor.posicion = resto - inicio;
    } else {
      cursor.posicion = 0;
      if (parte == TITULO) {
        cursor.parte = VERSOS;
        y += 5;
      } else {
        cursor.parte = parte == VERSOS && poema.note[0] ? ROTULO_NOTAS : FIN;
      }
    }
  }

  return cursor;
}

void dibujarPortada() {
  // Mezcla rojo y amarillo en un patrón de 4 por 4 píxeles.
  constexpr uint8_t trama[4][4] = {
    {0, 8, 2, 10}, {12, 4, 14, 6},
    {3, 11, 1, 9}, {15, 7, 13, 5}
  };
  epd.fillScreen(BBEP_YELLOW);
  for (int y = 0; y < 200; ++y) {
    for (int x = 0; x < 200; ++x) {
      if (trama[y % 4][x % 4] < 6) epd.drawPixel(x, y, BBEP_RED);
    }
  }

  // El contorno negro separa las letras de la trama naranja.
  for (int borde : {1, 0}) {
    const int tinta = borde ? BBEP_BLACK : BBEP_RED;
    for (unsigned y = 0; y < sizeof(TAO) / sizeof(TAO[0]); ++y) {
      for (int x = 0; x < 63; ++x) {
        if ((TAO[y] >> x) & 1ULL) {
          epd.fillRect(37 + 2 * x - borde, 56 + 2 * y - borde,
                       2 + 2 * borde, 2 + 2 * borde, tinta);
        }
      }
    }
  }

  constexpr char titulo[] = "Tao Te Qin";
  epd.setFont(Lora_10);
  BB_RECT caja{};
  epd.getStringBox(titulo, &caja);
  const int izquierda = (200 - caja.w) / 2;
  epd.setTextColor(BBEP_BLACK);
  for (int dy = -1; dy <= 1; ++dy) {
    for (int dx = -1; dx <= 1; ++dx) {
      epd.drawString(titulo, izquierda + dx, 132 + dy);
    }
  }
  epd.setTextColor(BBEP_YELLOW);
  epd.drawString(titulo, izquierda, 132);
}

class PulsadorPwr {
 public:
  void iniciar(bool despertado) {
    pendiente = Gesto::Nada;
    candidato = digitalRead(PWR) == LOW;
    pulsado = despertado || candidato;
    fase = despertado ? Fase::Pulsado : (pulsado ? Fase::Consumido : Fase::Libre);
    desdeFase = desdeCandidato = millis();
  }

  void actualizar() {
    const uint32_t ahora = millis();
    const bool nivelBajo = digitalRead(PWR) == LOW;
    if (nivelBajo != candidato) {
      candidato = nivelBajo;
      desdeCandidato = ahora;
    }

    if (fase == Fase::EsperaDoble && ahora - desdeFase >= 400 &&
        (!candidato || desdeCandidato - desdeFase >= 400)) {
      guardar(Gesto::Simple);
      fase = Fase::Libre;
    }

    if (pulsado != candidato && ahora - desdeCandidato >= 20) {
      pulsado = candidato;
      if (pulsado && fase == Fase::EsperaDoble) {
        guardar(Gesto::Doble);
        fase = Fase::Consumido;
      } else if (pulsado) {
        fase = Fase::Pulsado;
      } else {
        fase = fase == Fase::Pulsado ? Fase::EsperaDoble : Fase::Libre;
      }
      desdeFase = ahora;
    }

    if (fase == Fase::Pulsado && candidato && ahora - desdeFase >= 1000) {
      guardar(Gesto::Largo);
      fase = Fase::Consumido;
    }
  }

  Gesto tomar() {
    actualizar();
    while (pendiente == Gesto::Nada &&
           (fase == Fase::Pulsado || fase == Fase::EsperaDoble ||
            (fase == Fase::Libre && candidato))) {
      delay(5);
      actualizar();
    }
    const Gesto gesto = pendiente;
    pendiente = Gesto::Nada;
    return gesto;
  }

 private:
  enum class Fase : uint8_t { Libre, Pulsado, EsperaDoble, Consumido };
  Fase fase = Fase::Libre;
  Gesto pendiente = Gesto::Nada;
  bool candidato = false;
  bool pulsado = false;
  uint32_t desdeCandidato = 0;
  uint32_t desdeFase = 0;

  void guardar(Gesto gesto) {
    if (pendiente == Gesto::Nada || gesto != Gesto::Simple) pendiente = gesto;
  }
};

PulsadorPwr boton;

void pausarConPwr(uint32_t tiempo) {
  const uint32_t inicio = millis();
  while (millis() - inicio < tiempo) {
    boton.actualizar();
    delay(5);
  }
}

bool esperarBusy(int nivel, uint32_t limite) {
  const uint32_t inicio = millis();
  while (digitalRead(PANTALLA_BUSY) != nivel && millis() - inicio < limite) {
    boton.actualizar();
    delay(5);
  }
  return digitalRead(PANTALLA_BUSY) == nivel;
}

Refresco refrescarPantalla() {
  if (digitalRead(PANTALLA_BUSY) != HIGH ||
      epd.writePlane() != BBEP_SUCCESS) return Refresco::SinInicio;
  epd.writeCmd2(UC8151_DRF, 0x00);

  if (!esperarBusy(LOW, 3000)) return Refresco::SinInicio;
  return esperarBusy(HIGH, 45000) ? Refresco::Completo : Refresco::Incompleto;
}

Refresco mostrarUnaVez() {
  pinMode(PANTALLA_CS, OUTPUT);
  digitalWrite(PANTALLA_CS, HIGH);
  pinMode(PANTALLA_RST, OUTPUT);
  digitalWrite(PANTALLA_RST, HIGH);
  pinMode(PANTALLA_PWR, OUTPUT);
  digitalWrite(PANTALLA_PWR, LOW);
  pausarConPwr(200);
  digitalWrite(PANTALLA_RST, LOW);
  delay(2);
  digitalWrite(PANTALLA_RST, HIGH);
  pausarConPwr(200);
  epd.initIO(10, -1, PANTALLA_BUSY, PANTALLA_CS, 13, 12, 2000000);

  const Refresco resultado = refrescarPantalla();
  if (digitalRead(PANTALLA_BUSY) == HIGH) epd.sleep(DEEP_SLEEP);
  SPI.end();
  for (int pin : {8, 9, 10, 11, 12, 13}) pinMode(pin, INPUT);
  gpio_set_level(PANTALLA_PWR, 1);
  return resultado;
}

bool mostrarPantalla(bool portada, unsigned poema, unsigned pagina,
                     Cursor desde, Cursor &siguiente) {
  if (!epd.getBuffer() &&
      (epd.setPanelType(EP154YR_200x200) != BBEP_SUCCESS ||
       epd.allocBuffer() != BBEP_SUCCESS)) return false;

  if (portada) dibujarPortada();
  else siguiente = dibujarPagina(poema, pagina, desde);

  Refresco resultado = mostrarUnaVez();
  if (resultado == Refresco::SinInicio) {
    pausarConPwr(250);
    resultado = mostrarUnaVez();
  }
  return resultado == Refresco::Completo;
}

bool procesarLectura(Gesto gesto) {
  const bool primero = lectura.pagina == 0;
  const bool nuevo = primero || gesto == Gesto::Doble || time(nullptr) >= lectura.vence;
  const bool abrirPortada = !nuevo && gesto == Gesto::Largo && !lectura.portada;
  if (!nuevo && gesto != Gesto::Simple && !abrirPortada) return true;

  unsigned poema = lectura.poema;
  if (nuevo && !primero) {
    const unsigned otro = esp_random() % (POEM_COUNT - 1);
    poema = otro + (otro >= poema);
  }

  unsigned pagina = 1;
  Cursor desde{0, TITULO};
  if (!nuevo && lectura.portada) {
    pagina = lectura.pagina;
    desde = lectura.actual;
  } else if (!nuevo && lectura.siguiente.parte != FIN) {
    pagina = lectura.pagina + 1;
    desde = lectura.siguiente;
  }

  Cursor siguiente{};
  if (!mostrarPantalla(abrirPortada, poema, pagina, desde, siguiente)) return false;

  lectura.portada = abrirPortada;
  if (!abrirPortada) {
    lectura.poema = poema;
    lectura.pagina = pagina;
    lectura.actual = desde;
    lectura.siguiente = siguiente;
    if (nuevo) lectura.vence = time(nullptr) + INTERVALO;
  }
  return true;
}

void setup() {
  // El GPIO 17 mantiene la alimentación por batería.
  for (gpio_num_t pin : {BATERIA_PWR, AUDIO_PWR, PANTALLA_PWR}) {
    gpio_set_level(pin, 1);
    gpio_set_direction(pin, GPIO_MODE_OUTPUT);
    gpio_hold_dis(pin);
  }
  rtc_gpio_deinit(PWR);
  pinMode(PWR, INPUT_PULLUP);

  const bool pulsado = esp_sleep_get_wakeup_cause() == ESP_SLEEP_WAKEUP_EXT1 &&
                      !lectura.despertarAlSoltar;
  boton.iniciar(pulsado);

  bool ok = procesarLectura(boton.tomar());
  for (Gesto pendiente = boton.tomar(); pendiente != Gesto::Nada; pendiente = boton.tomar()) {
    ok = procesarLectura(pendiente);
  }

  rtc_gpio_hold_en(BATERIA_PWR);
  rtc_gpio_hold_en(PANTALLA_PWR);
  lectura.despertarAlSoltar = digitalRead(PWR) == LOW;
  esp_sleep_enable_ext1_wakeup_io(
      1ULL << PWR,
      lectura.despertarAlSoltar ? ESP_EXT1_WAKEUP_ANY_HIGH : ESP_EXT1_WAKEUP_ANY_LOW);

  const time_t restante = lectura.vence - time(nullptr);
  const uint64_t dormir = restante > 0 ? restante : (ok ? 1 : 60);
  esp_sleep_enable_timer_wakeup(1000000ULL * dormir);
  esp_deep_sleep_start();
}

void loop() {}