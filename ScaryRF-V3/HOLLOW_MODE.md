# Hollow Mode - Especificação do Protocolo (ESP-NOW)

> Documento de integração para implementar **Hollow Mode** em qualquer dispositivo
> ESP32, tornando-o compatível com o **Scary-RF**. É autossuficiente: você **não
> precisa** do código-fonte do Scary-RF para implementar isto.

Hollow Mode é um controle remoto "estilo AnyDesk" sobre **ESP-NOW**: um **Master**
enxerga a tela de um **Slave** (espelhada) e envia os botões; o **Slave** roda o
próprio firmware, controlável à distância. Este doc descreve o protocolo exato e
traz um **sketch de referência** de um Slave genérico.

O objetivo mais comum é: **implementar um Slave** no seu dispositivo para ser
controlado por um Scary-RF Master. Também descrevo o lado Master para o caso
inverso.

---

## 1. Conceitos e papéis

- **Master** - descobre Slaves, confirma o pareamento pelo **nome**, e então:
  envia o estado dos botões e desenha o framebuffer recebido.
- **Slave** - anuncia-se por broadcast com um **nome**, confirma o pareamento,
  e então: transmite seu framebuffer e reage aos botões recebidos.

Duas coisas **independentes**:

1. **Controle** = reagir ao bitmask de botões (+ handshake). Funciona sozinho.
2. **Espelho de tela** = enviar o framebuffer no formato certo. Opcional; se o seu
   display não for 128×64 ou você não ligar para o espelho, mande qualquer coisa
   (ou nada) - **os botões continuam controlando normalmente**.

---

## 2. Parâmetros de rádio (obrigatórios)

| Item              | Valor                                              |
|-------------------|----------------------------------------------------|
| Transporte        | ESP-NOW                                             |
| Modo WiFi         | `WIFI_STA` (station), sem conectar a nenhum AP      |
| **Canal WiFi**    | **1** (ambos os lados fixam o mesmo canal)          |
| Criptografia      | **desligada** (`encrypt = false`)                   |
| Peer de broadcast | `FF:FF:FF:FF:FF:FF` deve ser adicionado             |
| Peer unicast      | o MAC do par, adicionado ao concluir o pareamento   |

Os dois lados **devem** fixar o canal 1 (`esp_wifi_set_channel(1, WIFI_SECOND_CHAN_NONE)`)
depois de subir o WiFi em STA. Se os canais divergirem, nada é recebido.

**Long-Range (opcional):** o Scary-RF tem um toggle que ativa o PHY Long-Range do
ESP-NOW (`esp_wifi_set_protocol(WIFI_IF_STA, WIFI_PROTOCOL_LR)`), trocando throughput
por alcance. Se você ativar no Scary-RF, o **seu dispositivo precisa ativar o mesmo
modo** (com o mesmo `esp_wifi_set_protocol`), senão os dois **não se enxergam** -
LR e não-LR são incompatíveis no ar. É só ESP32/Espressif. Chame o `set_protocol`
logo após `WiFi.mode(WIFI_STA)` e antes do `esp_now_init()`. Sem LR, use o padrão
`WIFI_PROTOCOL_11B | WIFI_PROTOCOL_11G | WIFI_PROTOCOL_11N`.

**Endereçamento das mensagens:**

- Mensagens de controle (`DISCOVER`, `PAIRREQ`, `PAIRACK`, `BYE`) → **broadcast**.
- Dados de sessão (`BTN`, `FRAME`) → **unicast** ao MAC do par.
- Para **receber**, não é preciso ter o remetente como peer (o callback dispara
  para qualquer pacote destinado ao seu MAC ou ao broadcast). Para **enviar**
  unicast, o destino precisa estar registrado como peer.

---

## 3. Formato dos pacotes

O **primeiro byte** é o tipo. Tamanho máximo de um pacote ESP-NOW é 250 bytes.

| Tipo         | Valor  | Sentido          | Payload                                  |
|--------------|--------|------------------|------------------------------------------|
| `DISCOVER`   | `0x10` | Slave → broadcast| `data[1..]` = nome do Slave (string)     |
| `PAIRREQ`    | `0x11` | Master → Slave   | `data[1..]` = nome do Master (string)    |
| `PAIRACK`    | `0x12` | Slave → Master   | (sem payload; `len == 1`)                |
| `BYE`        | `0x13` | qualquer lado    | (sem payload) encerra a sessão           |
| `BTN`        | `0x01` | Master → Slave   | `data[1]` = bitmask dos botões           |
| `FRAME`      | `0x02` | Slave → Master   | `data[1]`=índice, `data[2]`=total, `data[3..]`=pedaço |

### 3.1 Strings de nome

- Enviadas **sem terminador nul**; o comprimento do pacote delimita a string.
  Ex.: nome "SENSOR" vira `[0x10]['S']['E']['N']['S']['O']['R']`, `len = 7`.
- Ao receber, leia `len - 1` bytes a partir de `data[1]` e trate como o nome.
- **Máx. 15 caracteres** (buffer de 16 com nul no seu lado).

### 3.2 Botões (`BTN`)

`data[1]` é um bitmask do **estado atual** (mantido/solto) de 5 botões:

| Bit  | Máscara | Botão   |
|------|---------|---------|
| 0    | `0x01`  | UP      |
| 1    | `0x02`  | DOWN    |
| 2    | `0x04`  | LEFT    |
| 3    | `0x08`  | RIGHT   |
| 4    | `0x10`  | OK      |

- O Master envia esse pacote **periodicamente** (~a cada 30 ms) com o estado atual.
- **Não** é um evento de "clique": é o estado contínuo. Para detectar um clique,
  o Slave deve olhar a **borda de subida** (bit passou de 0 para 1) comparando com
  o bitmask anterior. Para ações de "segurar" (hold), use o bit corrente.
- Semântica de navegação do Scary-RF (útil como convenção): **OK**=confirmar,
  **LEFT**=voltar, **UP/DOWN**=navegar/ajustar, **RIGHT**=ação secundária.

### 3.3 Framebuffer (`FRAME`)

- Tela alvo: **128 × 64 monocromática = 1024 bytes**.
- Enviada em blocos de até **200 bytes** → **6 blocos** (5×200 + 1×24).
- Header de cada bloco: `data[0]=0x02`, `data[1]=índice (0..5)`, `data[2]=total (6)`,
  seguido de `data[3..]` com o pedaço. O offset no buffer é `índice * 200`.
- **Layout dos 1024 bytes** = formato de página do SH1106/SSD1306 (o mesmo do
  U8g2 full-buffer): 8 páginas de 128 colunas; o byte no índice `pagina*128 + coluna`
  guarda 8 pixels **verticais**, com o **bit 0 (LSB) = pixel de cima**.
- **Rotação:** o Scary-RF usa `U8G2_R2` (180°) e **copia os bytes crus** no próprio
  buffer antes de mandar ao display, sem reinterpretar. Para a imagem espelhada
  não sair de cabeça pra baixo no Master, gere seu framebuffer com a **mesma
  rotação R2**. Jeito mais simples: use **U8g2 128×64 full-buffer com `U8G2_R2`** e
  envie o `getBufferPtr()` diretamente.
- Se o seu display não for 128×64 (ou você não quer espelho), pode não enviar
  `FRAME`, ou enviar uma tela de status própria. O controle não depende disto.

---

## 4. Máquina de estados

### 4.1 Como Slave (ser controlado por um Master)

```
[INICIO]
  WiFi STA, canal 1, esp_now_init, add peer broadcast
  papel = SLAVE, conectado = false
        │
        ▼
[PAREANDO]  (loop bloqueante ou não; sem sessão ainda)
  • a cada ~700 ms: envia DISCOVER(nome) em broadcast
  • ao receber PAIRREQ(nomeMaster):
        guarda MAC de origem e o nome; mostra "Pair with <nomeMaster>?"
        - usuário ACEITA:
              peerMac = MAC do Master; add peer unicast(peerMac)
              conectado = true
              envia PAIRACK  (pode enviar 2x para robustez)
              → vai para SESSÃO
        - usuário REJEITA: continua em PAREANDO
  • usuário pode SAIR (não parear)
        │
        ▼
[SESSÃO]  (rodando; idealmente o firmware normal segue em background)
  • a cada ~60 ms: envia FRAME (6 blocos) unicast para peerMac
  • ao receber BTN(bitmask) DO peerMac: aplica aos botões
        (borda de subida = clique; bit atual = hold)
  • ao receber BYE do peerMac: encerra sessão
  • (opcional) gesto local de "Close Session" → envia BYE e encerra
        │
        ▼
[FIM] remove peers/deinit, WiFi off (ou volta ao estado normal)
```

Regras de filtragem:
- Antes de conectar, só processe `PAIRREQ` (e ignore `BTN`/`FRAME`).
- Depois de conectar, **só aceite pacotes cujo MAC de origem == peerMac**.

### 4.2 Como Master (controlar um Slave, p. ex. um Scary-RF)

```
[INICIO] WiFi STA, canal 1, esp_now_init, add peer broadcast; papel = MASTER
        ▼
[DESCOBRINDO]
  • coleta DISCOVER(nome) de Slaves (lista MAC+nome; expira itens > 3 s sem beacon)
  • mostra "Pair with <nome>?"; usuário escolhe e confirma:
        peerMac = MAC do Slave; add peer unicast(peerMac)
        envia PAIRREQ(meuNome) (repita a cada ~250 ms por ~6 s)
        ao receber PAIRACK do peerMac → conectado
        ▼
[SESSÃO]
  • a cada ~30 ms: envia BTN(bitmask do estado atual dos botões) unicast p/ peerMac
  • ao receber FRAME do peerMac: remonta os 6 blocos em 1024 bytes e desenha
  • Close Session (gesto local) → envia BYE e encerra
        ▼
[FIM] deinit / WiFi off
```

---

## 5. Assinatura do callback de recepção (compatibilidade de core)

A assinatura do `esp_now_register_recv_cb` mudou entre versões do core ESP32:

- **Core ≤ 2.x (IDF4):** `void cb(const uint8_t *mac, const uint8_t *data, int len)`
- **Core 3.x (IDF5):**   `void cb(const esp_now_recv_info_t *info, const uint8_t *data, int len)`
  (o MAC de origem é `info->src_addr`)

O Scary-RF-alvo usa a forma **≤ 2.x**. O sketch de referência abaixo cobre as duas
com um `#if`.

---

## 6. Constantes (copie exatamente)

```c
#define HOLLOW_PKT_BTN       0x01
#define HOLLOW_PKT_FRAME     0x02
#define HOLLOW_PKT_DISCOVER  0x10
#define HOLLOW_PKT_PAIRREQ   0x11
#define HOLLOW_PKT_PAIRACK   0x12
#define HOLLOW_PKT_BYE       0x13

#define HOLLOW_CHANNEL       1     // canal WiFi fixo dos dois lados
#define HOLLOW_CHUNK         200   // bytes de tela por pacote
#define HOLLOW_FB_SIZE       1024  // 128x64 / 8
#define HOLLOW_FRAME_MS      60    // período de envio da tela (Slave)
#define HOLLOW_BTN_MS        30    // período de envio dos botões (Master)
#define HOLLOW_DISCOVER_MS   700   // período do beacon (Slave)
#define HOLLOW_NAMELEN       16    // nome: até 15 chars + nul
```

---

## 7. Sketch de referência - Slave genérico (ESP32 + Arduino)

Slave mínimo, compatível com um Scary-RF Master. Usa **U8g2** só para gerar o
framebuffer 128×64 (troque pela sua UI). O tratamento dos botões está isolado na
função `onButtons()` - é ali que você liga o controle às funções do seu device.

```cpp
#include <WiFi.h>
#include <esp_now.h>
#include <esp_wifi.h>
#include <U8g2lib.h>   // opcional: só para o espelho de tela

// ---- Protocolo Hollow Mode ----
#define HOLLOW_PKT_BTN       0x01
#define HOLLOW_PKT_FRAME     0x02
#define HOLLOW_PKT_DISCOVER  0x10
#define HOLLOW_PKT_PAIRREQ   0x11
#define HOLLOW_PKT_PAIRACK   0x12
#define HOLLOW_PKT_BYE       0x13
#define HOLLOW_CHANNEL       1
#define HOLLOW_CHUNK         200
#define HOLLOW_FB_SIZE       1024
#define HOLLOW_FRAME_MS      60
#define HOLLOW_DISCOVER_MS   700
#define HOLLOW_NAMELEN       16

// Bits do bitmask de botões
#define BTN_UP    0x01
#define BTN_DOWN  0x02
#define BTN_LEFT  0x04
#define BTN_RIGHT 0x08
#define BTN_OK    0x10

// >>> Ajuste: nome que aparece no Master ao parear <<<
const char *DEVICE_NAME = "MyDevice";

// Display 128x64 em full-buffer, MESMA rotação do Scary-RF (R2).
// Troque o construtor pelo do SEU display (SSD1306/SH1106/etc.).
U8G2_SSD1306_128X64_NONAME_F_HW_I2C u8g2(U8G2_R2, U8X8_PIN_NONE);

static const uint8_t BCAST[6] = { 0xFF,0xFF,0xFF,0xFF,0xFF,0xFF };

volatile bool connected = false;
uint8_t peerMac[6] = {0};
volatile bool pairReqPending = false;
uint8_t reqMac[6];
char     reqName[HOLLOW_NAMELEN];
volatile bool byeGot = false;
volatile uint8_t btnMask = 0, btnPrev = 0;

// ---- Peers ----
void addPeer(const uint8_t *mac) {
  if (esp_now_is_peer_exist(mac)) return;
  esp_now_peer_info_t p; memset(&p, 0, sizeof(p));
  memcpy(p.peer_addr, mac, 6);
  p.channel = 0; p.encrypt = false; p.ifidx = WIFI_IF_STA;
  esp_now_add_peer(&p);
}

void sendCtrl(uint8_t type, const char *name) {
  uint8_t pkt[1 + HOLLOW_NAMELEN]; pkt[0] = type; int n = 0;
  if (name) while (n < HOLLOW_NAMELEN - 1 && name[n]) { pkt[1+n] = name[n]; n++; }
  esp_now_send(BCAST, pkt, 1 + n);
}

void copyName(char *dst, const uint8_t *src, int maxsrc) {
  int n = 0;
  while (n < HOLLOW_NAMELEN-1 && n < maxsrc && src[n]) { dst[n] = src[n]; n++; }
  dst[n] = 0;
}

// ---- Callback de recepção (cobre core <=2.x e 3.x) ----
#if defined(ESP_ARDUINO_VERSION_MAJOR) && (ESP_ARDUINO_VERSION_MAJOR >= 3)
void onRecv(const esp_now_recv_info_t *info, const uint8_t *data, int len) {
  const uint8_t *mac = info->src_addr;
#else
void onRecv(const uint8_t *mac, const uint8_t *data, int len) {
#endif
  if (len < 1) return;
  uint8_t type = data[0];

  if (connected) {
    if (memcmp(mac, peerMac, 6) != 0) return;          // só o par
    if (type == HOLLOW_PKT_BYE)  { byeGot = true; return; }
    if (type == HOLLOW_PKT_BTN && len >= 2) { btnMask = data[1]; return; }
    return;
  }
  // fase de pareamento
  if (type == HOLLOW_PKT_PAIRREQ) {
    memcpy(reqMac, mac, 6);
    copyName(reqName, data + 1, len - 1);
    pairReqPending = true;
  }
}

// ---- Envio do framebuffer (6 blocos) ----
void sendFrame() {
  uint8_t *fb = u8g2.getBufferPtr();     // 1024 bytes no layout SH1106/SSD1306
  if (!fb) return;
  const int count = (HOLLOW_FB_SIZE + HOLLOW_CHUNK - 1) / HOLLOW_CHUNK; // 6
  uint8_t pkt[3 + HOLLOW_CHUNK];
  for (int i = 0; i < count; i++) {
    int off = i * HOLLOW_CHUNK;
    int l = HOLLOW_FB_SIZE - off; if (l > HOLLOW_CHUNK) l = HOLLOW_CHUNK;
    pkt[0] = HOLLOW_PKT_FRAME; pkt[1] = i; pkt[2] = count;
    memcpy(pkt + 3, fb + off, l);
    esp_now_send(peerMac, pkt, 3 + l);
    delay(2);                             // espaça p/ não estourar a fila
  }
}

// >>> Ajuste: aqui você reage aos botões do Master <<<
// 'pressed' = borda de subida (clique). 'held' = estado atual (segurando).
void onButtons(uint8_t pressed, uint8_t held) {
  if (pressed & BTN_OK)    { /* confirmar */ }
  if (pressed & BTN_UP)    { /* navegar p/ cima */ }
  if (pressed & BTN_DOWN)  { /* navegar p/ baixo */ }
  if (pressed & BTN_LEFT)  { /* voltar */ }
  if (pressed & BTN_RIGHT) { /* ação secundária */ }
  // Ex.: mostrar no OLED
  u8g2.clearBuffer();
  u8g2.setFont(u8g2_font_6x10_tf);
  u8g2.drawStr(0, 12, "Hollow Slave");
  char l[24]; snprintf(l, sizeof(l), "btn: 0x%02X", held);
  u8g2.drawStr(0, 28, l);
  u8g2.sendBuffer();
}

// Ligue LONG_RANGE = true SOMENTE se o outro lado (Scary-RF) também estiver em LR.
#define LONG_RANGE false

void espnowBegin() {
  WiFi.mode(WIFI_STA);
  WiFi.disconnect(false, true);
  if (LONG_RANGE)
    esp_wifi_set_protocol(WIFI_IF_STA, WIFI_PROTOCOL_LR);
  else
    esp_wifi_set_protocol(WIFI_IF_STA,
      WIFI_PROTOCOL_11B | WIFI_PROTOCOL_11G | WIFI_PROTOCOL_11N);
  esp_wifi_set_channel(HOLLOW_CHANNEL, WIFI_SECOND_CHAN_NONE);
  esp_now_init();
  esp_now_register_recv_cb(onRecv);
  addPeer(BCAST);
}

void setup() {
  Serial.begin(115200);
  u8g2.begin();
  espnowBegin();
}

void loop() {
  static unsigned long lastBeacon = 0, lastFrame = 0;
  unsigned long now = millis();

  if (!connected) {
    // Anuncia-se
    if (now - lastBeacon > HOLLOW_DISCOVER_MS) {
      lastBeacon = now; sendCtrl(HOLLOW_PKT_DISCOVER, DEVICE_NAME);
    }
    // Pedido de pareamento chegou? (aqui: aceita automático; adicione confirmação
    // na sua UI se quiser mostrar "Pair with <reqName>?")
    if (pairReqPending) {
      pairReqPending = false;
      memcpy(peerMac, reqMac, 6);
      addPeer(peerMac);
      connected = true;
      sendCtrl(HOLLOW_PKT_PAIRACK, NULL);
      delay(30);
      sendCtrl(HOLLOW_PKT_PAIRACK, NULL);
      Serial.printf("Paired with %s\n", reqName);
    }
  } else {
    if (byeGot) {                 // par encerrou
      byeGot = false; connected = false; btnMask = btnPrev = 0;
      Serial.println("Session closed");
      return;
    }
    // Processa botões (borda de subida = clique)
    uint8_t m = btnMask;
    uint8_t pressed = m & ~btnPrev;
    if (pressed || m != btnPrev) onButtons(pressed, m);
    btnPrev = m;

    // Espelha a tela
    if (now - lastFrame > HOLLOW_FRAME_MS) { lastFrame = now; sendFrame(); }
  }
  delay(5);
}
```

**Notas do sketch:**
- Aceita o pareamento **automaticamente**. Para reproduzir a confirmação do
  Scary-RF ("Pair with `<nome>`?"), mostre `reqName` e só chame o bloco de aceite
  após o usuário confirmar.
- `onButtons()` é o ponto de integração com as funções do seu dispositivo.
- Se **não** for usar espelho de tela, remova o U8g2 e o `sendFrame()` - o controle
  continua funcionando.
- Para um "Close Session" a partir do Slave, envie `sendCtrl(HOLLOW_PKT_BYE, NULL)`
  e volte para `connected = false`.

---

## 7.1 Slave com tela DIFERENTE ou sem tela (buffer virtual 128×64)

O Master do Scary-RF **sempre** interpreta o `FRAME` como uma imagem **128×64
monocromática, layout de página, rotação R2**. O seu Slave **não precisa ter esse
display** - basta manter um **buffer virtual (offscreen) de 1024 bytes** nesse
formato, desenhar nele o que quiser e enviá-lo. Isso vale para telas coloridas,
tamanhos diferentes, ou aparelhos **headless** (sem tela alguma).

> Lembre: se você **não** quer espelho, simplesmente não envie `FRAME` - o controle
> por botões continua funcionando. As opções abaixo são só para **ter** espelho
> num aparelho de tela diferente/headless.

### Opção A - U8g2 offscreen (mais fácil de desenhar)

Crie uma instância U8g2 **full-buffer 128×64 com `U8G2_R2`** usada **só como memória**:
nunca chame `begin()` nem `sendBuffer()` nela (não há painel por trás). Você desenha
com a API normal do U8g2 e envia o `getBufferPtr()`. Seu display real (se houver) é
controlado à parte, do seu jeito.

```cpp
// Buffer virtual 128x64 (R2 casa com o Master do Scary-RF). NÃO chame begin().
U8G2_SSD1306_128X64_NONAME_F_HW_I2C vscr(U8G2_R2, U8X8_PIN_NONE);

void setup() {
  // vscr NÃO é inicializado com begin(): é só um buffer na RAM.
  vscr.setFont(u8g2_font_6x10_tf);
  // ... inicialize seu display real / rádio normalmente ...
  espnowBegin();
}

// Desenha a "tela espelhada" que o Master vai ver.
void drawMirror(uint8_t held) {
  vscr.clearBuffer();
  vscr.setFont(u8g2_font_6x10_tf);
  vscr.drawStr(0, 12, "Meu Device");
  char l[24]; snprintf(l, sizeof(l), "btn: 0x%02X", held);
  vscr.drawStr(0, 28, l);
  // (não chame vscr.sendBuffer(): não há painel)
}

// No sendFrame(), troque a fonte do buffer:
//   uint8_t *fb = vscr.getBufferPtr();   // em vez de u8g2.getBufferPtr()
```

### Opção B - Buffer cru 1024 bytes (sem U8g2, para qualquer stack)

Se você usa outra lib de display (TFT, etc.) ou quer zero dependência, monte os
1024 bytes você mesmo. A função `vPixel()` abaixo já **embute a rotação R2**, então
a imagem aparece na orientação certa no Master do Scary-RF.

```cpp
static uint8_t vbuf[1024];   // 128x64, layout de página (8 páginas x 128 colunas)

void vClear() { memset(vbuf, 0, sizeof(vbuf)); }

// Acende/apaga um pixel em coordenadas "de cabeça pra cima" (0,0 = topo-esq).
// O mapeamento (127-x, 63-y) pré-rotaciona 180° para casar com o R2 do Master.
void vPixel(int x, int y, bool on) {
  if (x < 0 || x >= 128 || y < 0 || y >= 64) return;
  int rx = 127 - x, ry = 63 - y;          // R2
  int idx = (ry >> 3) * 128 + rx;         // página = ry/8
  uint8_t bit = 1 << (ry & 7);            // bit0 (LSB) = topo da página
  if (on) vbuf[idx] |= bit; else vbuf[idx] &= ~bit;
}

// Retângulo cheio simples (exemplo de primitiva).
void vFillRect(int x, int y, int w, int h, bool on) {
  for (int j = 0; j < h; j++)
    for (int i = 0; i < w; i++) vPixel(x + i, y + j, on);
}

// Exemplo: desenhe seu mirror e depois envie vbuf em vez de getBufferPtr().
void drawMirrorRaw(uint8_t held) {
  vClear();
  vFillRect(0, 0, 128, 10, true);        // barra de título
  if (held & BTN_OK) vFillRect(60, 30, 8, 8, true);
  // ... desenhe texto/ícones com sua própria rotina de fontes ...
}

// No sendFrame(), use:  uint8_t *fb = vbuf;
```

> Se você **não** embutir o R2 (Opção B com `vPixel` mapeando direto `x,y`), a imagem
> aparece invertida 180° no Master do Scary-RF. Com U8g2 (Opção A), basta usar
> `U8G2_R2` no construtor. Se o *seu* aparelho for o Master, você escolhe como
> renderizar e a rotação é problema seu, não do protocolo.

---

## 8. Checklist mínimo de compatibilidade (Slave)

- [ ] WiFi em `WIFI_STA`, **canal 1**, ESP-NOW iniciado, peer de broadcast adicionado.
- [ ] Envia `DISCOVER` (0x10) + nome, em broadcast, a cada ~700 ms enquanto não conectado.
- [ ] Ao receber `PAIRREQ` (0x11): guarda o MAC de origem, (opcional) confirma, envia
      `PAIRACK` (0x12) e passa a `connected`, adicionando o Master como peer unicast.
- [ ] Depois de conectado, só aceita pacotes do MAC do par.
- [ ] Ao receber `BTN` (0x01): lê `data[1]` como bitmask e age (borda de subida = clique).
- [ ] Ao receber `BYE` (0x13): encerra a sessão.
- [ ] (Opcional, para o espelho) envia `FRAME` (0x02) com 6 blocos de um framebuffer
      **128×64, layout SH1106/SSD1306, rotação R2**, unicast para o par.

Cumprindo os itens sem os opcionais, o seu dispositivo **já é controlável** por um
Scary-RF Master (só não mostra tela espelhada).

---

## 9. Limitações e cuidados

- **ESP-NOW usa o rádio WiFi.** Se o seu firmware alternar o WiFi para outra coisa
  (conectar em AP, modo promíscuo, etc.), o link Hollow cai. Mantenha STA/canal 1
  durante a sessão.
- **Sem criptografia** e pareamento simples por MAC: adequado para uso hobby/local.
  Não é um canal seguro.
- **Alcance/perda de pacotes:** `FRAME` é best-effort; blocos podem se perder e a
  imagem "rasga" por um quadro - o próximo quadro completo recupera. Botões são
  reenviados periodicamente (estado contínuo), então um pacote perdido se corrige
  no próximo ciclo.
- Um único par por vez, por padrão (trava no primeiro MAC). Para múltiplos pares,
  estenda a filtragem/roteamento por MAC.
