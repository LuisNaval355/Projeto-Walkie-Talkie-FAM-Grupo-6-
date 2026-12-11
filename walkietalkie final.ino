#include <Wire.h>
#include "SSD1306Wire.h"
#include <WiFi.h>
#include "esp_mac.h"

// [PING-PONG] bibliotecas do ESP-NOW
#include <esp_now.h>
#include <esp_wifi.h>
#include "esp_idf_version.h"

// 1. Inicialização do Display OLED (0x3c, SDA = Pino 5, SCL = Pino 4)
SSD1306Wire display(0x3c, 5, 4);

// 3. Configurações e Calibração da Bateria
#define BATTERY_PIN 34
#define NUM_AMOSTRAS 128

const float V_MAX = 4.2;
const float V_MIN = 3.3;
const float FATOR_DIVISOR = 3.076; // Obs: aferir com multímetro na bancada

// 4. Configurações do Botão e Microfone
#define BUTTON_PIN 26       // Botão PTT com interrupção externa
#define DEBOUNCE_PTT_MS 35  // Tempo de filtro debounce em ms
#define MIC_PIN 35          // Pino Analógico do microfone
#define INTERVALO_DISPLAY_MS 50 // Atualização não-bloqueante do OLED (20 FPS)

int telaAtual = 0;

// [MODIFICADO - SEGURANÇA] Credenciais sanitizadas para repositório público
const char* ssid = "SEU_WIFI_AQUI";
const char* password = "SUA_SENHA_AQUI";

// [MODIFICADO - ISR & DEBOUNCE] Variáveis voláteis compartilhadas com a interrupção
volatile bool eventoBotaoPendente = false;
volatile uint32_t ultimoTempoIsrMs = 0;
bool estadoEstavelBotao = HIGH; // Pull-up ativo (HIGH = solto, LOW = pressionado)

// ============================================================
// [PING-PONG] ESP-NOW P2P CRIPTOGRAFADO
// Só fala com a placa do grupo AM-032 (MAC 0C:B8:15:C4:D9:CC)
// ============================================================

uint8_t macPar[6] = {0x0C, 0xB8, 0x15, 0xC4, 0xD9, 0xCC};

const char CHAVE_PMK[] = "AM032_PMK_2026!!";
const char CHAVE_LMK[] = "AM032_LMK_2026!!";

#define CANAL_ESPNOW 1
#define GRUPO_ID     0xA032

#define INTERVALO_PING       1000
#define INTERVALO_HEARTBEAT  200
#define TIMEOUT_ESTADO       800
#define TIMEOUT_LINK         3000

enum TipoPacote : uint8_t
{
  PKT_PING   = 1,
  PKT_PONG   = 2,
  PKT_ESTADO = 3
};

enum EstadoRadio : uint8_t
{
  RADIO_OCIOSO    = 0,
  RADIO_FALANDO   = 1,
  RADIO_ESCUTANDO = 2
};

typedef struct __attribute__((packed))
{
  uint16_t grupo;
  uint8_t  tipo;
  uint8_t  estado;
  uint32_t seq;
  uint32_t tempoEnvio;
  float    tensaoBateria;
  uint8_t  bateria;
  int8_t   rssiVisto;
} Pacote;

typedef struct
{
  Pacote  dados;
  uint8_t mac[6];
  int8_t  rssi;
} PacoteRecebido;

QueueHandle_t filaRx;

// Telemetria enviada para a outra placa (atualizada no loop)
float ppTensao = 0;
int   ppBateria = 0;

uint8_t macLocal[6];
bool    pareado = false;
bool    jaRecebeu = false;

volatile uint32_t enviosOk = 0;
volatile uint32_t enviosFalha = 0;

uint32_t seqEnvio = 0;
uint32_t pingsEnviados = 0;
uint32_t pongsRecebidos = 0;

unsigned long ultimoPacoteRecebido = 0;
bool  linkAtivo = false;
float rssiFiltrado = -100;
int   rttMs = -1;

float tensaoPar = 0;
int   bateriaPar = 0;
int   rssiVistoPeloPar = 0;

// Estados do botão de falar (só um fala por vez)
bool pttPressionado = false;
EstadoRadio estadoRadio = RADIO_OCIOSO;
EstadoRadio estadoRemoto = RADIO_OCIOSO;
unsigned long ultimoEstadoRemoto = 0;
unsigned long ultimoHeartbeat = 0;
bool canalOcupado = false;

// ============================================================
// [MODIFICADO - ISR DO BOTÃO PTT] Executada na RAM (IRAM_ATTR)
// ============================================================
void IRAM_ATTR isrBotaoPTT()
{
  eventoBotaoPendente = true;
  ultimoTempoIsrMs = millis();
}

String macParaTexto(const uint8_t *mac)
{
  char buf[18];
  snprintf(buf, sizeof(buf), "%02X:%02X:%02X:%02X:%02X:%02X",
           mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
  return String(buf);
}

const char* nomeEstado(EstadoRadio e)
{
  switch (e)
  {
    case RADIO_FALANDO:   return "FALANDO";
    case RADIO_ESCUTANDO: return "ESCUTANDO";
    default:              return "OCIOSO";
  }
}

#if ESP_IDF_VERSION_MAJOR < 5
volatile int8_t rssiPromiscuo = -100;

void callbackPromiscuo(void *buf, wifi_promiscuous_pkt_type_t tipo)
{
  if (tipo != WIFI_PKT_MGMT)
    return;

  const wifi_promiscuous_pkt_t *pkt = (const wifi_promiscuous_pkt_t *)buf;

  if (pkt->payload[0] != 0xD0)
    return;

  if (memcmp(pkt->payload + 10, macPar, 6) != 0)
    return;

  rssiPromiscuo = pkt->rx_ctrl.rssi;
}
#endif

#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(5, 5, 0)
void aoEnviar(const wifi_tx_info_t *info, esp_now_send_status_t status)
#else
void aoEnviar(const uint8_t *mac, esp_now_send_status_t status)
#endif
{
  if (status == ESP_NOW_SEND_SUCCESS)
    enviosOk++;
  else
    enviosFalha++;
}

void enfileirarPacote(const uint8_t *mac, const uint8_t *dados, int tamanho, int8_t rssi)
{
  if (memcmp(mac, macPar, 6) != 0)
    return;

  if (tamanho != sizeof(Pacote))
    return;

  PacoteRecebido r;
  memcpy(&r.dados, dados, sizeof(Pacote));

  if (r.dados.grupo != GRUPO_ID)
    return;

  memcpy(r.mac, mac, 6);
  r.rssi = rssi;

  xQueueSend(filaRx, &r, 0);
}

#if ESP_IDF_VERSION_MAJOR >= 5
void aoReceber(const esp_now_recv_info_t *info, const uint8_t *dados, int tamanho)
{
  enfileirarPacote(info->src_addr, dados, tamanho, info->rx_ctrl->rssi);
}
#else
void aoReceber(const uint8_t *mac, const uint8_t *dados, int tamanho)
{
  enfileirarPacote(mac, dados, tamanho, rssiPromiscuo);
}
#endif

bool adicionarPeer(const uint8_t *mac)
{
  if (esp_now_is_peer_exist(mac))
    return true;

  esp_now_peer_info_t peer = {};
  memcpy(peer.peer_addr, mac, 6);
  peer.channel = CANAL_ESPNOW;
  peer.ifidx = WIFI_IF_STA;
  peer.encrypt = true;
  memcpy(peer.lmk, CHAVE_LMK, 16);

  return esp_now_add_peer(&peer) == ESP_OK;
}

void enviarPacote(uint8_t tipo, uint32_t tempoEnvio)
{
  if (!pareado)
    return;

  Pacote p;

  p.grupo = GRUPO_ID;
  p.tipo = tipo;
  p.estado = estadoRadio;
  p.seq = ++seqEnvio;
  p.tempoEnvio = tempoEnvio;
  p.tensaoBateria = ppTensao;
  p.bateria = ppBateria;
  p.rssiVisto = (int8_t)round(rssiFiltrado);

  if (esp_now_send(macPar, (uint8_t *)&p, sizeof(p)) != ESP_OK)
    enviosFalha++;
}

void processarPacotes()
{
  PacoteRecebido r;

  while (xQueueReceive(filaRx, &r, 0) == pdTRUE)
  {
    unsigned long agora = millis();

    if (!jaRecebeu)
    {
      jaRecebeu = true;
      Serial.print("[PAR] Conectado com ");
      Serial.println(macParaTexto(macPar));
    }

    if (!linkAtivo)
      rssiFiltrado = r.rssi;
    else
      rssiFiltrado = (rssiFiltrado * 0.7) + (r.rssi * 0.3);

    ultimoPacoteRecebido = agora;
    linkAtivo = true;

    tensaoPar = r.dados.tensaoBateria;
    bateriaPar = r.dados.bateria;
    rssiVistoPeloPar = r.dados.rssiVisto;

    estadoRemoto = (EstadoRadio)r.dados.estado;
    ultimoEstadoRemoto = agora;

    switch (r.dados.tipo)
    {
      case PKT_PING:
        enviarPacote(PKT_PONG, r.dados.tempoEnvio);
        break;

      case PKT_PONG:
        rttMs = millis() - r.dados.tempoEnvio;
        pongsRecebidos++;

        Serial.print("[PONG] RTT ");
        Serial.print(rttMs);
        Serial.print(" ms | Par: ");
        Serial.print(tensaoPar, 2);
        Serial.print(" V ");
        Serial.print(bateriaPar);
        Serial.print("% | RSSI aqui: ");
        Serial.print(r.rssi);
        Serial.print(" dBm | RSSI la: ");
        Serial.print(rssiVistoPeloPar);
        Serial.print(" dBm | Estado par: ");
        Serial.println(nomeEstado(estadoRemoto));
        break;

      case PKT_ESTADO:
        Serial.print("[ESTADO PAR] ");
        Serial.println(nomeEstado(estadoRemoto));
        break;
    }
  }
}

// Só um fala por vez. Se os dois apertarem juntos, ganha o MAC maior.
bool venceDesempate()
{
  return memcmp(macLocal, macPar, 6) > 0;
}

void atualizarEstadoRadio(unsigned long agora)
{
  bool remotoFalando = linkAtivo
                    && estadoRemoto == RADIO_FALANDO
                    && (agora - ultimoEstadoRemoto < TIMEOUT_ESTADO);

  EstadoRadio novo;

  if (pttPressionado)
  {
    if (!remotoFalando)
      novo = RADIO_FALANDO;
    else if (estadoRadio == RADIO_FALANDO && venceDesempate())
      novo = RADIO_FALANDO;
    else
      novo = RADIO_ESCUTANDO;
  }
  else
  {
    novo = remotoFalando ? RADIO_ESCUTANDO : RADIO_OCIOSO;
  }

  canalOcupado = pttPressionado && (novo == RADIO_ESCUTANDO);

  if (novo != estadoRadio)
  {
    estadoRadio = novo;

    Serial.print("[ESTADO] ");
    Serial.println(nomeEstado(estadoRadio));

    enviarPacote(PKT_ESTADO, millis());
    ultimoHeartbeat = agora;
  }

  if (estadoRadio == RADIO_FALANDO
      && agora - ultimoHeartbeat >= INTERVALO_HEARTBEAT)
  {
    ultimoHeartbeat = agora;
    enviarPacote(PKT_ESTADO, millis());
  }
}

void iniciarEspNow()
{
  filaRx = xQueueCreate(16, sizeof(PacoteRecebido));

  WiFi.disconnect();

  esp_wifi_set_promiscuous(true);
  esp_wifi_set_channel(CANAL_ESPNOW, WIFI_SECOND_CHAN_NONE);

#if ESP_IDF_VERSION_MAJOR < 5
  esp_wifi_set_promiscuous_rx_cb(callbackPromiscuo);
#else
  esp_wifi_set_promiscuous(false);
#endif

  esp_wifi_get_mac(WIFI_IF_STA, macLocal);

  Serial.print("MAC do par: ");
  Serial.println(macParaTexto(macPar));

  if (esp_now_init() != ESP_OK)
  {
    Serial.println("ERRO: falha ao iniciar ESP-NOW");
    return;
  }

  esp_now_set_pmk((const uint8_t *)CHAVE_PMK);

  esp_now_register_send_cb(aoEnviar);
  esp_now_register_recv_cb(aoReceber);

  if (!adicionarPeer(macPar))
  {
    Serial.println("ERRO: falha ao adicionar o par");
    return;
  }

  pareado = true;

  Serial.println("ESP-NOW P2P criptografado pronto. Aguardando par...");
}

void atualizarEspNow()
{
  static unsigned long ultimoPing = 0;
  static unsigned long ultimaStats = 0;

  unsigned long agora = millis();

  processarPacotes();

  linkAtivo = jaRecebeu && (agora - ultimoPacoteRecebido < TIMEOUT_LINK);

  if (agora - ultimoPing >= INTERVALO_PING)
  {
    ultimoPing = agora;
    enviarPacote(PKT_PING, millis());
    pingsEnviados++;
  }

  if (agora - ultimaStats >= 5000)
  {
    ultimaStats = agora;

    int perda = 0;
    if (pingsEnviados > 0)
      perda = 100 - (int)((pongsRecebidos * 100) / pingsEnviados);

    Serial.print("[STATS] Envios OK: ");
    Serial.print(enviosOk);
    Serial.print(" | Falhas: ");
    Serial.print(enviosFalha);
    Serial.print(" | Pings: ");
    Serial.print(pingsEnviados);
    Serial.print(" | Pongs: ");
    Serial.print(pongsRecebidos);
    Serial.print(" | Perda: ");
    Serial.print(perda);
    Serial.print("% | ");
    Serial.println(linkAtivo ? "CONECTADO" : (jaRecebeu ? "PAR PERDIDO" : "AGUARDANDO PAR"));
  }
}

// ============================================================
// [PING-PONG] FIM DO BLOCO ESP-NOW
// ============================================================

void setup() {
  pinMode(BATTERY_PIN, INPUT);
  pinMode(MIC_PIN, INPUT);
  analogSetAttenuation(ADC_11db);

  Serial.begin(115200);

  display.init();

  // Tela de Abertura
  display.clear();
  display.setFont(ArialMT_Plain_10);
  display.setTextAlignment(TEXT_ALIGN_CENTER);
  display.drawString(64, 10, "INICIANDO SISTEMA");
  display.drawString(64, 30, "MAC Address:");
  display.drawString(64, 45, getDefaultMacAddress());
  display.display();
  delay(4000);

  printMAC();

  // [MODIFICADO - ISR] Configura o pino PTT com pull-up interno e associa a interrupção
  pinMode(BUTTON_PIN, INPUT_PULLUP);
  estadoEstavelBotao = digitalRead(BUTTON_PIN);
  attachInterrupt(digitalPinToInterrupt(BUTTON_PIN), isrBotaoPTT, CHANGE);

  // [MODIFICADO - LIMPEZA] Removida chamada duplicada de WiFi.mode(WIFI_STA)
  WiFi.mode(WIFI_STA);

  // [PING-PONG] WiFi.begin desativado: conectado no hotspot a placa
  // muda de canal e o ESP-NOW para de funcionar.
  // WiFi.begin(ssid, password);
  iniciarEspNow();
}

void loop() {
  unsigned long agora = millis();

  // [PING-PONG] ping, pong e telemetria
  atualizarEspNow();

  // --- [MODIFICADO] PROCESSAMENTO DO BOTÃO PTT COM ISR + DEBOUNCE ---
  if (eventoBotaoPendente && (agora - ultimoTempoIsrMs >= DEBOUNCE_PTT_MS)) {
    noInterrupts();
    eventoBotaoPendente = false;
    interrupts();

    estadoEstavelBotao = digitalRead(BUTTON_PIN);
  }

  pttPressionado = (estadoEstavelBotao == LOW);
  atualizarEstadoRadio(agora);

  if (estadoRadio == RADIO_FALANDO) telaAtual = 1;
  else if (estadoRadio == RADIO_ESCUTANDO) telaAtual = 2;
  else telaAtual = 0;

  // --- LEITURA REAL DO RSSI ---
  int barrasRSSI = 0;
  long rssiReal = 0;

  if (linkAtivo) {
    rssiReal = (long)rssiFiltrado;

    // Mapeamento padrão de RSSI em dBm para barras
    if (rssiReal > -55) {
      barrasRSSI = 3;      // Sinal Excelente
    } else if (rssiReal > -75) {
      barrasRSSI = 2;      // Sinal Bom
    } else if (rssiReal > -90) {
      barrasRSSI = 1;      // Sinal Fraco
    } else {
      barrasRSSI = 0;      // Sinal Crítico
    }
  }

  // --- [MODIFICADO] LEITURA CALIBRADA DA BATERIA (analogReadMilliVolts) ---
  uint32_t somaMilliVolts = 0;
  for (int i = 0; i < NUM_AMOSTRAS; i++) {
    somaMilliVolts += analogReadMilliVolts(BATTERY_PIN);
    delayMicroseconds(100);
  }

  float mediaMilliVolts = somaMilliVolts / (float)NUM_AMOSTRAS;
  float tensaoPino = mediaMilliVolts / 1000.0;
  float tensaoBateria = tensaoPino * FATOR_DIVISOR;

  tensaoBateria = constrain(tensaoBateria, 0.0, V_MAX);
  int porcentagem = (int)(((tensaoBateria - V_MIN) / (V_MAX - V_MIN)) * 100.0);
  porcentagem = constrain(porcentagem, 0, 100);

  // [PING-PONG] telemetria enviada para a outra placa
  ppTensao = tensaoBateria;
  ppBateria = porcentagem;

  // --- LEITURA DO MICROFONE (Janela de Pico a Pico) ---
  int maxMic = 0;
  int minMic = 4095;

  // Faz 40 leituras rápidas para capturar o topo e o fundo da onda sonora
  for (int i = 0; i < 40; i++) {
    int leitura = analogRead(MIC_PIN);
    if (leitura > maxMic) maxMic = leitura;
    if (leitura < minMic) minMic = leitura;
  }

  // A amplitude real é a diferença entre o máximo e o mínimo captado
  int amplitudeMic = maxMic - minMic;

  // Definição das barras baseada na lógica de amplitude
  int barrasMic = 0;
  if (amplitudeMic > 1500) barrasMic = 4;      // Som muito alto
  else if (amplitudeMic > 800) barrasMic = 3;  // Som alto
  else if (amplitudeMic > 300) barrasMic = 2;  // Som médio
  else if (amplitudeMic > 100) barrasMic = 1;  // Som baixo

  // [MODIFICADO - LIMPEZA] Removida variável não utilizada: int ping = random(12, 25);

  // --- [MODIFICADO] RENDERIZAÇÃO GRÁFICA NÃO-BLOQUEANTE (SEM delay(50)) ---
  static unsigned long ultimaAtualizacaoDisplay = 0;
  if (agora - ultimaAtualizacaoDisplay >= INTERVALO_DISPLAY_MS) {
    ultimaAtualizacaoDisplay = agora;

    display.clear();

    if (telaAtual == 0) {
      // ==========================================
      // TELA 0: DASHBOARD PRINCIPAL
      // ==========================================
      display.drawLine(0, 26, 128, 26);
      display.setFont(ArialMT_Plain_10);

      display.setTextAlignment(TEXT_ALIGN_LEFT);

      // Mostra o RSSI real se conectado, ou "Desc." se desconectado
      if (linkAtivo) {
        display.drawString(16, 0, String(rssiReal) + "dBm");
      } else {
        display.drawString(16, 0, "Desc.");
      }

      // DESENHO DINÂMICO DAS BARRAS DE SINAL
      if (barrasRSSI >= 1) display.fillRect(0, 16, 3, 4);
      else display.drawRect(0, 16, 3, 4);

      if (barrasRSSI >= 2) display.fillRect(5, 14, 3, 6);
      else display.drawRect(5, 14, 3, 6);

      if (barrasRSSI >= 3) display.fillRect(10, 12, 3, 8);
      else display.drawRect(10, 12, 3, 8);

      display.setTextAlignment(TEXT_ALIGN_RIGHT);
      display.drawString(92, 2, String(tensaoBateria, 1) + "V");
      display.drawRect(96, 2, 26, 12);
      display.fillRect(122, 5, 2, 6);
      int larguraPreenchimento = (porcentagem * 22) / 100;
      if (larguraPreenchimento > 0) {
        display.fillRect(98, 4, larguraPreenchimento, 8);
      }

      display.drawRect(10, 34, 10, 14);
      display.drawLine(15, 48, 15, 56);
      display.drawLine(8, 56, 22, 56);

      display.setTextAlignment(TEXT_ALIGN_LEFT);
      display.setFont(ArialMT_Plain_16);
      display.drawString(28, 30, "Walkie Talkie");

      display.setFont(ArialMT_Plain_10);
      display.setTextAlignment(TEXT_ALIGN_RIGHT);
      display.drawString(128, 54, getDefaultMacAddress());

    } else if (telaAtual == 1) {
      // ==========================================
      // TELA 1: TELA DE GRAVAÇÃO (BOTÃO PRESSIONADO)
      // ==========================================
      display.setTextAlignment(TEXT_ALIGN_CENTER);
      display.setFont(ArialMT_Plain_16);
      display.drawString(64, 0, "Falando...");

      display.setFont(ArialMT_Plain_10);
      display.setTextAlignment(TEXT_ALIGN_CENTER);
      display.drawString(64, 52, "Sinal Mic: " + String(amplitudeMic));

      int larguraBarra = 6;
      int espacoBarra = 4;

      int totalLargura = (4 * larguraBarra) + (3 * espacoBarra); // 36 pixels
      int xBase = (128 - totalLargura) / 2; // Centraliza no eixo X (~46)
      int yBase = 44;

      for (int b = 0; b < 4; b++) {
        int altBarra = 8 + (b * 5);
        int xAtual = xBase + (b * (larguraBarra + espacoBarra));

        if (b < barrasMic) {
          display.fillRect(xAtual, yBase - altBarra, larguraBarra, altBarra);
        } else {
          display.drawRect(xAtual, yBase - altBarra, larguraBarra, altBarra);
        }
      }
    } else {
      // ==========================================
      // TELA 2: ESCUTANDO (A OUTRA PLACA ESTÁ FALANDO)
      // ==========================================
      display.setTextAlignment(TEXT_ALIGN_CENTER);
      display.setFont(ArialMT_Plain_16);
      display.drawString(64, 10, canalOcupado ? "Canal ocupado" : "Escutando...");

      display.setFont(ArialMT_Plain_10);
      display.drawString(64, 36, "Par falando");
    }

    display.display();
  }

  while (Serial.available()) {
    Serial.read();
    printMAC();
  }
}

void printMAC() {
  Serial.println("Interface\t\t\t\t\t\tMAC address");
  Serial.print("Wi-Fi Station\t");
  Serial.println(getDefaultMacAddress());
}

String getDefaultMacAddress() {
  String mac = "";
  unsigned char mac_base[6] = {0};
  if (esp_efuse_mac_get_default(mac_base) == ESP_OK) {
    char buffer[18];
    sprintf(buffer, "%02X:%02X:%02X:%02X:%02X:%02X", mac_base[0], mac_base[1], mac_base[2], mac_base[3], mac_base[4], mac_base[5]);
    mac = buffer;
  }
  return mac;
}