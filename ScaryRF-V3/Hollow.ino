#include "scrbtm.h"
#include <esp_now.h>
#include <WiFi.h>
#include <esp_wifi.h>

// ====================================================================
//  HOLLOW MODE - controle remoto tipo "AnyDesk" via ESP-NOW
//
//    Master : descobre um Slave, confirma o pareamento pelo NOME dele,
//             e entao ve a tela do Slave e envia os 5 botoes.
//    Slave  : anuncia-se por broadcast; ao receber um pedido, pede
//             confirmacao ("Pair with <nome>?"). Se aceito, roda o
//             firmware normal, controlavel a distancia.
//
//  Fluxo de pareamento (nome vem de Config -> deviceName):
//    1. Slave transmite DISCOVER (broadcast) com seu nome.
//    2. Master lista os Slaves e mostra "Pair with <nome>?".
//    3. OK no Master -> envia PAIRREQ (com o nome do Master) ao Slave.
//    4. Slave mostra "Pair with <nome do Master>?"; OK -> envia PAIRACK.
//    5. Conectados. "Close Session" fica disponivel dos dois lados.
//
//  Protocolo (1o byte = tipo):
//    0x01 BTN     Master->Slave : data[1] = bitmask dos botoes
//                 bit0=UP bit1=DOWN bit2=LEFT bit3=RIGHT bit4=OK
//    0x02 FRAME   Slave->Master : data[1]=indice, data[2]=total,
//                 data[3..] = pedaco do framebuffer de 1024 bytes
//    0x10 DISCOVER Slave->* : data[1..] = nome (string) do Slave
//    0x11 PAIRREQ Master->Slave : data[1..] = nome do Master
//    0x12 PAIRACK Slave->Master : (sem payload) aceite
//    0x13 BYE     * : encerra a sessao dos dois lados
//
//  API de ESP-NOW no formato do ESP32 core 1.0.x (recv cb com
//  (const uint8_t* mac, ...)). No core 2.x muda p/ esp_now_recv_info_t.
// ====================================================================

#define HOLLOW_PKT_BTN      0x01
#define HOLLOW_PKT_FRAME    0x02
#define HOLLOW_PKT_DISCOVER 0x10
#define HOLLOW_PKT_PAIRREQ  0x11
#define HOLLOW_PKT_PAIRACK  0x12
#define HOLLOW_PKT_BYE      0x13

#define HOLLOW_CHANNEL    1        // ambos os lados fixam o mesmo canal WiFi
#define HOLLOW_CHUNK      200      // bytes de tela por pacote (<250 do ESP-NOW)
#define HOLLOW_FB_SIZE    1024     // 128x64 / 8 = buffer do SH1106
#define HOLLOW_FRAME_MS   60       // periodo de envio da tela pelo Slave (~16fps)
#define HOLLOW_BTN_MS     30       // periodo de envio dos botoes pelo Master
#define HOLLOW_DISCOVER_MS 700     // periodo do beacon do Slave
#define HOLLOW_NAMELEN    16
#define HOLLOW_MAXDEV     6        // Slaves simultaneos que o Master lista

// Papel atual deste dispositivo.
enum HollowRole { HOLLOW_NONE, HOLLOW_MASTER, HOLLOW_SLAVE };
static volatile int hollowRole = HOLLOW_NONE;

static const uint8_t HOLLOW_BCAST[6] = { 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF };

// True apos o handshake concluir; libera BTN/FRAME e o "Close Session".
static volatile bool hollowConnected = false;

// MAC do par (definido ao parear). Depois de conectado so aceitamos ele.
static uint8_t hollowPeerMac[6] = { 0 };

// Estado do Slave rodando em background (task de espelho da tela).
bool hollowSlaveActive = false;
static TaskHandle_t hollowScreenTaskHandle = NULL;

// --- Reassembly do framebuffer recebido (lado Master) ---
static volatile uint8_t hollowRxFrame[HOLLOW_FB_SIZE];
static volatile uint8_t hollowRxMask = 0;
static volatile bool    hollowFrameReady = false;
static volatile unsigned long hollowLastFrameMs = 0;

// --- Descoberta / pareamento (compartilhado com o recv cb) ---
struct HollowDev { uint8_t mac[6]; char name[HOLLOW_NAMELEN]; unsigned long lastSeen; };
static HollowDev hollowDevs[HOLLOW_MAXDEV];
static volatile int hollowDevCount = 0;          // Slaves vistos pelo Master

static volatile bool hollowPairReqPending = false; // Slave: chegou pedido
static uint8_t hollowReqMac[6];
static char    hollowReqName[HOLLOW_NAMELEN];

static volatile bool hollowAckGot = false;         // Master: Slave aceitou
static volatile bool hollowByeGot = false;         // qualquer lado: par saiu

// Copia segura de string de um payload (garante terminacao e limite).
static void hollowCopyName(char *dst, const uint8_t *src, int maxsrc) {
  int n = 0;
  while (n < HOLLOW_NAMELEN - 1 && n < maxsrc && src[n] != 0) { dst[n] = (char)src[n]; n++; }
  dst[n] = 0;
}

// ==================== CALLBACK DE RECEPCAO ====================
static void hollowRecvCb(const uint8_t *mac, const uint8_t *data, int len) {
  if (len < 1) return;
  uint8_t type = data[0];

  // ---------- Fase conectada ----------
  if (hollowConnected) {
    if (memcmp(mac, hollowPeerMac, 6) != 0) return; // so o par

    if (type == HOLLOW_PKT_BYE) { hollowByeGot = true; return; }

    if (hollowRole == HOLLOW_SLAVE && type == HOLLOW_PKT_BTN && len >= 2) {
      uint8_t m = data[1];
      btnUp.applyRemote(m & 0x01);
      btnDown.applyRemote(m & 0x02);
      btnLeft.applyRemote(m & 0x04);
      btnRight.applyRemote(m & 0x08);
      btnOk.applyRemote(m & 0x10);
      return;
    }

    if (hollowRole == HOLLOW_MASTER && type == HOLLOW_PKT_FRAME && len >= 4) {
      uint8_t idx = data[1], count = data[2];
      if (count == 0 || count > 8 || idx >= count) return;
      int offset = idx * HOLLOW_CHUNK;
      int dlen = len - 3;
      if (offset + dlen > HOLLOW_FB_SIZE) dlen = HOLLOW_FB_SIZE - offset;
      if (dlen <= 0) return;
      memcpy((void *)(hollowRxFrame + offset), data + 3, dlen);
      hollowRxMask |= (1 << idx);
      if (hollowRxMask == (uint8_t)((1 << count) - 1)) {
        hollowRxMask = 0;
        hollowFrameReady = true;
        hollowLastFrameMs = millis();
      }
    }
    return;
  }

  // ---------- Fase de pareamento ----------
  if (hollowRole == HOLLOW_MASTER && type == HOLLOW_PKT_DISCOVER) {
    // Atualiza/insere o Slave na lista de descobertos.
    for (int i = 0; i < hollowDevCount; i++) {
      if (memcmp(hollowDevs[i].mac, mac, 6) == 0) {
        hollowDevs[i].lastSeen = millis();
        hollowCopyName(hollowDevs[i].name, data + 1, len - 1);
        return;
      }
    }
    if (hollowDevCount < HOLLOW_MAXDEV) {
      memcpy(hollowDevs[hollowDevCount].mac, mac, 6);
      hollowCopyName(hollowDevs[hollowDevCount].name, data + 1, len - 1);
      hollowDevs[hollowDevCount].lastSeen = millis();
      hollowDevCount++;
    }
    return;
  }

  if (hollowRole == HOLLOW_MASTER && type == HOLLOW_PKT_PAIRACK) {
    if (memcmp(mac, hollowPeerMac, 6) == 0) hollowAckGot = true;
    return;
  }

  if (hollowRole == HOLLOW_SLAVE && type == HOLLOW_PKT_PAIRREQ) {
    memcpy(hollowReqMac, mac, 6);
    hollowCopyName(hollowReqName, data + 1, len - 1);
    hollowPairReqPending = true;
    return;
  }
}

// ==================== INIT / DEINIT ESP-NOW ====================
// Remove a ISR do RCSwitch na GPIO 4 antes de mexer no WiFi (cache da flash
// desligado + ruido de RF na GPIO 4 = crash "Cache disabled"), como nos modos
// WiFi/BLE. Depois sobe STA, fixa o canal e inicia o ESP-NOW.
static bool hollowEspNowBegin() {
  mySwitch.disableReceive();
  detachInterrupt(digitalPinToInterrupt(RX_PIN));

  WiFi.mode(WIFI_STA);
  WiFi.disconnect(false, true);

  // Long-Range (opcional): melhora a sensibilidade/alcance em troca de taxa.
  // AMBOS os lados precisam estar no mesmo modo, senao nao se enxergam.
  if (config.longRange) {
    esp_wifi_set_protocol(WIFI_IF_STA, WIFI_PROTOCOL_LR);
  } else {
    esp_wifi_set_protocol(WIFI_IF_STA,
      WIFI_PROTOCOL_11B | WIFI_PROTOCOL_11G | WIFI_PROTOCOL_11N);
  }

  esp_wifi_set_channel(HOLLOW_CHANNEL, WIFI_SECOND_CHAN_NONE);

  if (esp_now_init() != ESP_OK) return false;
  esp_now_register_recv_cb(hollowRecvCb);

  esp_now_peer_info_t peer;
  memset(&peer, 0, sizeof(peer));
  memcpy(peer.peer_addr, HOLLOW_BCAST, 6);
  peer.channel = 0;          // 0 = canal atual (ja fixado acima)
  peer.encrypt = false;
  peer.ifidx = WIFI_IF_STA;
  esp_now_add_peer(&peer);

  hollowConnected = false;
  hollowAckGot = false;
  hollowByeGot = false;
  hollowPairReqPending = false;
  hollowDevCount = 0;
  return true;
}

static void hollowEspNowEnd() {
  esp_now_unregister_recv_cb();
  esp_now_del_peer(HOLLOW_BCAST);
  esp_now_deinit();
  WiFi.mode(WIFI_OFF);
  hollowRole = HOLLOW_NONE;
  hollowConnected = false;
}

// Liga/desliga o Long-Range. NAO persiste: sempre volta a OFF ao reiniciar, entao
// e preciso ativar quando precisar de alcance. Os dois aparelhos precisam ficar no
// MESMO modo para conseguirem parear.
void HollowToggleLR() {
  config.longRange = !config.longRange;
  showMessage("Hollow LongRange", config.longRange ? "ON (more range)" : "OFF (faster)",
              "Set on BOTH units");
  delay(1200);
}

// Envia um pacote pequeno de controle (opcionalmente com um nome anexado).
static void hollowSendCtrl(uint8_t type, const char *name) {
  uint8_t pkt[1 + HOLLOW_NAMELEN];
  pkt[0] = type;
  int n = 0;
  if (name) { while (n < HOLLOW_NAMELEN - 1 && name[n]) { pkt[1 + n] = name[n]; n++; } }
  esp_now_send(HOLLOW_BCAST, pkt, 1 + n);
}

// ==================== ENVIO DA TELA (lado Slave) ====================
static void hollowSendFrame() {
  uint8_t *fb = u8g2.getBufferPtr();
  if (!fb) return;

  const int count = (HOLLOW_FB_SIZE + HOLLOW_CHUNK - 1) / HOLLOW_CHUNK;
  uint8_t pkt[3 + HOLLOW_CHUNK];

  for (int i = 0; i < count; i++) {
    int offset = i * HOLLOW_CHUNK;
    int len = HOLLOW_FB_SIZE - offset;
    if (len > HOLLOW_CHUNK) len = HOLLOW_CHUNK;
    pkt[0] = HOLLOW_PKT_FRAME;
    pkt[1] = i;
    pkt[2] = count;
    memcpy(pkt + 3, fb + offset, len);
    esp_now_send(hollowPeerMac, pkt, 3 + len);
    vTaskDelay(pdMS_TO_TICKS(2));
  }
}

static void hollowScreenTask(void *arg) {
  while (hollowRole == HOLLOW_SLAVE && hollowConnected) {
    hollowSendFrame();
    vTaskDelay(pdMS_TO_TICKS(HOLLOW_FRAME_MS));
  }
  hollowScreenTaskHandle = NULL;
  vTaskDelete(NULL);
}

// Registra o par como peer unicast (alem do broadcast) para tela/botoes.
static void hollowAddPeer(const uint8_t *mac) {
  if (esp_now_is_peer_exist(mac)) return;
  esp_now_peer_info_t peer;
  memset(&peer, 0, sizeof(peer));
  memcpy(peer.peer_addr, mac, 6);
  peer.channel = 0;
  peer.encrypt = false;
  peer.ifidx = WIFI_IF_STA;
  esp_now_add_peer(&peer);
}

// ==================== MASTER: DESCOBERTA + PAREAMENTO ====================
// Retorna true se conectou (hollowPeerMac preenchido); false se o usuario saiu.
static bool hollowMasterDiscover() {
  int sel = 0;
  unsigned long lastDraw = 0;

  while (true) {
    // Expira Slaves que sumiram (>3s sem beacon) e ajusta a selecao.
    unsigned long now = millis();
    for (int i = 0; i < hollowDevCount; ) {
      if (now - hollowDevs[i].lastSeen > 3000) {
        for (int j = i; j < hollowDevCount - 1; j++) hollowDevs[j] = hollowDevs[j + 1];
        hollowDevCount--;
      } else i++;
    }
    if (sel >= hollowDevCount) sel = hollowDevCount > 0 ? hollowDevCount - 1 : 0;

    if (btnLeft.isPressed()) return false;              // sair
    if (hollowDevCount > 0) {
      if (btnDown.isPressed()) sel = (sel + 1) % hollowDevCount;
      if (btnUp.isPressed())   sel = (sel - 1 + hollowDevCount) % hollowDevCount;

      if (btnOk.isPressed()) {
        // Pede pareamento ao Slave selecionado e espera o aceite.
        memcpy(hollowPeerMac, hollowDevs[sel].mac, 6);
        hollowAddPeer(hollowPeerMac);
        hollowAckGot = false;
        char nm[HOLLOW_NAMELEN]; strncpy(nm, hollowDevs[sel].name, HOLLOW_NAMELEN);
        hollowSendCtrl(HOLLOW_PKT_PAIRREQ, config.deviceName);

        unsigned long t0 = millis();
        showMessage("Hollow Master", nm, "Waiting accept...");
        while (millis() - t0 < 6000) {
          if (hollowAckGot) { hollowConnected = true; return true; }
          if (btnLeft.isPressed()) break;               // cancela a espera
          hollowSendCtrl(HOLLOW_PKT_PAIRREQ, config.deviceName);
          delay(250);
        }
        showMessage("Hollow Master", "No answer", nm);
        delay(800);
        lastDraw = 0; // forca redesenho da lista
      }
    }

    if (now - lastDraw > 200) {
      lastDraw = now;
      u8g2.clearBuffer();
      u8g2.setFont(u8g2_font_6x10_tf);
      if (hollowDevCount == 0) {
        u8g2.drawStr(0, 12, "Hollow Master");
        u8g2.drawStr(0, 28, "Scanning...");
      } else {
        u8g2.drawStr(0, 12, "Pair with:");
        char line[22];
        snprintf(line, sizeof(line), "%d/%d %s", sel + 1, hollowDevCount, hollowDevs[sel].name);
        u8g2.drawStr(0, 28, line);
      }
      // LR precisa bater nos dois aparelhos, senao nem se enxergam.
      u8g2.setFont(u8g2_font_5x7_tf);
      u8g2.drawStr(96, 8, config.longRange ? "LR:ON" : "LR:off");
      u8g2.setFont(u8g2_font_6x10_tf);
      static const CmdEntry c[] = {
        { CMD_OK, "Pair" }, { CMD_DOWN, "Next" }, { CMD_LEFT, "Exit" }
      };
      drawCommandBar(c, 3);
      u8g2.sendBuffer();
    }
    delay(10);
  }
}

// ==================== MASTER: SESSAO CONECTADA ====================
static void hollowMasterSession() {
  hollowFrameReady = false;
  hollowRxMask = 0;
  hollowLastFrameMs = 0;
  showMessage("Hollow Master", "Connected", "L+R = Close");

  unsigned long lastBtn = 0;
  unsigned long lrHeldSince = 0;

  while (true) {
    unsigned long now = millis();
    if (hollowByeGot) break; // Slave encerrou

    // ---- Close Session: acorde LEFT+RIGHT (nunca ocorre na navegacao) ----
    if (btnLeft.isHeld() && btnRight.isHeld()) {
      if (lrHeldSince == 0) lrHeldSince = now;
      else if (now - lrHeldSince > 700) break;
    } else {
      lrHeldSince = 0;
    }

    // ---- Envia o estado dos 5 botoes ----
    if (now - lastBtn >= HOLLOW_BTN_MS) {
      lastBtn = now;
      uint8_t mask = 0;
      // Durante o gesto de fechar, nao repassa os botoes (evita "back" no Slave).
      if (lrHeldSince == 0) {
        if (btnUp.isHeld())    mask |= 0x01;
        if (btnDown.isHeld())  mask |= 0x02;
        if (btnLeft.isHeld())  mask |= 0x04;
        if (btnRight.isHeld()) mask |= 0x08;
        if (btnOk.isHeld())    mask |= 0x10;
      }
      uint8_t pkt[2] = { HOLLOW_PKT_BTN, mask };
      esp_now_send(hollowPeerMac, pkt, 2);
    }

    // ---- Desenha a tela recebida ----
    if (hollowFrameReady) {
      hollowFrameReady = false;
      memcpy(u8g2.getBufferPtr(), (const void *)hollowRxFrame, HOLLOW_FB_SIZE);
      u8g2.sendBuffer();
    } else if (hollowLastFrameMs != 0 && now - hollowLastFrameMs > 3000) {
      static unsigned long lastMsg = 0;
      if (now - lastMsg > 500) {
        lastMsg = now;
        showMessage("Hollow Master", "Link lost...", "L+R = Close");
      }
    }
    delay(5);
  }

  // Encerra a sessao dos dois lados.
  uint8_t rel[2] = { HOLLOW_PKT_BTN, 0x00 };
  esp_now_send(hollowPeerMac, rel, 2);
  hollowSendCtrl(HOLLOW_PKT_BYE, NULL);
  delay(40);
}

// Entrada do modo Master (chamada pela maquina de estados).
void HollowMaster() {
  if (!hollowEspNowBegin()) {
    showMessage("Hollow Master", "ESP-NOW init fail");
    delay(1200);
    return;
  }
  hollowRole = HOLLOW_MASTER;

  if (hollowMasterDiscover()) hollowMasterSession();

  hollowEspNowEnd();
  showMessage("Hollow Master", "Session closed");
  delay(600);
}

// ==================== SLAVE ====================
// Fase de pareamento (bloqueante): anuncia-se e pede confirmacao ao receber
// um pedido. Retorna true se pareou; false se o usuario saiu.
static bool hollowSlavePairing() {
  unsigned long lastBeacon = 0, lastDraw = 0;

  while (true) {
    unsigned long now = millis();

    if (now - lastBeacon > HOLLOW_DISCOVER_MS) {
      lastBeacon = now;
      hollowSendCtrl(HOLLOW_PKT_DISCOVER, config.deviceName);
    }

    if (hollowPairReqPending) {
      // Mostra "Pair with <nome do Master>?" e espera decisao.
      char nm[HOLLOW_NAMELEN]; strncpy(nm, hollowReqName, HOLLOW_NAMELEN);
      u8g2.clearBuffer();
      u8g2.setFont(u8g2_font_6x10_tf);
      u8g2.drawStr(0, 12, "Pair with:");
      u8g2.drawStr(0, 28, nm);
      static const CmdEntry c[] = { { CMD_OK, "Accept" }, { CMD_RIGHT, "Reject" } };
      drawCommandBar(c, 2);
      u8g2.sendBuffer();

      if (btnOk.isPressed()) {
        memcpy(hollowPeerMac, hollowReqMac, 6);
        hollowAddPeer(hollowPeerMac);
        hollowConnected = true;
        hollowSendCtrl(HOLLOW_PKT_PAIRACK, NULL);
        delay(30);
        hollowSendCtrl(HOLLOW_PKT_PAIRACK, NULL); // reforca (pacote pequeno)
        return true;
      }
      if (btnRight.isPressed()) { hollowPairReqPending = false; lastDraw = 0; }
    } else {
      if (btnLeft.isPressed()) return false; // sair sem parear
      if (now - lastDraw > 300) {
        lastDraw = now;
        u8g2.clearBuffer();
        u8g2.setFont(u8g2_font_6x10_tf);
        u8g2.drawStr(0, 12, "Hollow Slave");
        char line[22];
        snprintf(line, sizeof(line), "Name: %s", config.deviceName);
        u8g2.drawStr(0, 28, line);
        u8g2.setFont(u8g2_font_5x7_tf);
        u8g2.drawStr(96, 8, config.longRange ? "LR:ON" : "LR:off");
        u8g2.setFont(u8g2_font_6x10_tf);
        u8g2.drawStr(0, 40, "Waiting master...");
        static const CmdEntry c[] = { { CMD_LEFT, "Exit" } };
        drawCommandBar(c, 1);
        u8g2.sendBuffer();
      }
    }
    delay(10);
  }
}

// Entrada do modo Slave: pareia e, se conectado, liga o espelho em background
// e devolve o controle ao menu (firmware inteiro controlavel a distancia).
void HollowSlaveStart() {
  if (hollowSlaveActive) { showMessage("Hollow Slave", "Already ON"); delay(800); return; }

  if (!hollowEspNowBegin()) {
    showMessage("Hollow Slave", "ESP-NOW init fail");
    delay(1200);
    return;
  }
  hollowRole = HOLLOW_SLAVE;

  if (!hollowSlavePairing()) { hollowEspNowEnd(); return; }

  hollowSlaveActive = true;
  xTaskCreatePinnedToCore(hollowScreenTask, "hollowScr", 4096, NULL, 1,
                          &hollowScreenTaskHandle, 0);
  showMessage("Hollow Slave", "Connected!", "Remote control on");
  delay(1200);
}

// Para o Slave e devolve o radio ao estado normal.
static void hollowSlaveStop() {
  hollowConnected = false; // faz a task de tela encerrar
  hollowRole = HOLLOW_NONE;
  unsigned long t0 = millis();
  while (hollowScreenTaskHandle != NULL && millis() - t0 < 300) delay(5);

  btnUp.applyRemote(false);   btnDown.applyRemote(false);
  btnLeft.applyRemote(false); btnRight.applyRemote(false);
  btnOk.applyRemote(false);

  hollowEspNowEnd();
  hollowSlaveActive = false;
  showMessage("Hollow Slave", "Session closed");
  delay(800);
}

// Chamado a cada loop(): fecha a sessao se o Master mandou BYE, ou se o gesto
// fisico LEFT+RIGHT for mantido ~1.5s aqui no Slave (estado fisico puro, para
// nao confundir com os botoes injetados pelo Master).
void hollowSlavePoll() {
  if (!hollowSlaveActive) return;

  if (hollowByeGot) { hollowSlaveStop(); return; }

  static unsigned long lrHeldSince = 0;
  if (btnLeft.isHeldPhysical() && btnRight.isHeldPhysical()) {
    if (lrHeldSince == 0) lrHeldSince = millis();
    else if (millis() - lrHeldSince > 1500) { lrHeldSince = 0; hollowSlaveStop(); }
  } else {
    lrHeldSince = 0;
  }
}
