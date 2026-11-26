

/*
  ESP32 + RC522 + INVENTÁRIO RFID

  REDES:
  - Heloisa
  - eduroam (WPA2 Enterprise / PEAP)

  RC522:
  SDA/SS = GPIO 5
  RST    = GPIO 22

  TRAVA:
  GPIO 4

  SERVIDOR:
  Render

  FUNCIONAMENTO:
  1. ESP32 conecta no Wi-Fi.
  2. ESP32 avisa o servidor que está online.
  3. RC522 lê a tag.
  4. ESP32 coloca o UID em uma fila e a tarefa de rede envia ao servidor.
  5. Servidor decide retirada/devolução.
  6. Servidor cria comando para a trava quando necessário.
  7. Tarefa de rede consulta o comando sem bloquear a leitura RFID.
  8. Na retirada, GPIO 4 permanece liberado até a leitura correta da tag do objeto.
  9. ESP32 confirma o comando ao servidor.

  IMPORTANTE:
  NÃO ligue trava/solenoide diretamente no GPIO 4.
  Use relé, MOSFET, transistor/driver e fonte adequada.
*/

#include <WiFi.h>
#include <HTTPClient.h>
#include <WiFiClientSecure.h>
#include <SPI.h>
#include <MFRC522.h>

#include "segredos.h"

// A leitura RFID roda no loop principal. Toda comunicação HTTP fica
// em uma tarefa separada para que a espera do servidor não bloqueie o RC522.
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"

struct MensagemRFID {
  char uid[24];
};

QueueHandle_t filaRFID = nullptr;
TaskHandle_t tarefaRedeHandle = nullptr;


// ============================================================
// RC522
// ============================================================

#define SS_PIN 5
#define RST_PIN 22

MFRC522 rfid(SS_PIN, RST_PIN);


// ============================================================
// TRAVA
// ============================================================

#define TRAVA_PIN 4

/*
  true:
    LOW  = trava liberada
    HIGH = estado normal

  false:
    HIGH = trava liberada
    LOW  = estado normal
*/



//..........................................................................................
// ALTERE SOMENTE ESTA OPÇÃO SE A POLARIDADE DO RELÉ FOR DIFERENTE:
// true  = relé acionado por LOW  (repouso HIGH / abertura LOW)
// false = relé acionado por HIGH (repouso LOW  / abertura HIGH)
const bool TRAVA_ATIVA_LOW = false;
//const bool TRAVA_ATIVA_LOW = true  ; // EM CASO DA LOGICA ESTA ERRADA
//..................................................................................................







const unsigned long TEMPO_TRAVA_PADRAO = 20000; // 20 segundos para abertura temporizada após devolução

bool travaAtiva = false;

unsigned long travaDesligaEm = 0;


// ============================================================
// SERVIDOR
// ============================================================

const unsigned long HTTP_TIMEOUT_RFID = 7000;

const unsigned long HTTP_TIMEOUT_COMANDO = 3500;


// ============================================================
// CONTROLE RFID
// ============================================================

String ultimoUID = "";

unsigned long ultimaLeitura = 0;

const unsigned long TEMPO_ANTI_DUPLICACAO = 1300;

// Verificacao e recuperacao do RC522 sem reiniciar o ESP32.
unsigned long ultimaVerificacaoRC522 = 0;
const unsigned long INTERVALO_VERIFICACAO_RC522 = 2500;
byte falhasConsecutivasRC522 = 0;
const byte LIMITE_FALHAS_RC522 = 3;


// ============================================================
// PING DO SERVIDOR
// ============================================================

unsigned long ultimoPing = 0;

const unsigned long INTERVALO_PING =
  10UL * 60UL * 1000UL;


// ============================================================
// CONTROLE DAS REDES
// ============================================================

int redeAtual = -1;


// ============================================================
// CONTROLE DOS COMANDOS DA TRAVA
// ============================================================

unsigned long ultimaConsultaComando = 0;

const unsigned long INTERVALO_COMANDO = 1200;

long ultimoComandoExecutado = 0;

long ultimoComandoConfirmado = 0;

unsigned long ultimaTentativaConfirmacao = 0;

const unsigned long INTERVALO_RECONFIRMACAO = 2000;


// ============================================================
// TRAVA - ESTADO NORMAL
// ============================================================

void travaNormal() {

  if (TRAVA_ATIVA_LOW) {

    digitalWrite(
      TRAVA_PIN,
      HIGH
    );

  } else {

    digitalWrite(
      TRAVA_PIN,
      LOW
    );

  }

  travaAtiva = false;

  travaDesligaEm = 0;
}


// ============================================================
// TRAVA - LIBERAR
// ============================================================

void liberarTrava(unsigned long tempoMs) {

  // tempoMs == 0 significa abertura sem limite de tempo (retirada).
  // tempoMs > 0 fecha automaticamente após o período (devolução).


  if (TRAVA_ATIVA_LOW) {

    digitalWrite(
      TRAVA_PIN,
      LOW
    );

  } else {

    digitalWrite(
      TRAVA_PIN,
      HIGH
    );

  }


  travaAtiva = true;

  travaDesligaEm =
    (tempoMs > 0) ? millis() + tempoMs : 0;


  Serial.println();

  Serial.println(
    "=============================="
  );

  Serial.println(
    "TRAVA LIBERADA"
  );

  Serial.print(
    "GPIO: "
  );

  Serial.println(
    TRAVA_PIN
  );

  Serial.print(
    "Tempo: "
  );

  if (tempoMs == 0) {
    Serial.println("Ate receber comando de fechamento");
  } else {
    Serial.print(tempoMs);
    Serial.println(" ms");
  }

  Serial.println(
    "=============================="
  );
}


// ============================================================
// ATUALIZAR TRAVA
// ============================================================

void atualizarTrava() {

  if (!travaAtiva) {

    return;
  }


  if (
    travaDesligaEm > 0 &&
    (long)(millis() - travaDesligaEm) >= 0
  ) {

    travaNormal();

    Serial.println(
      "Trava voltou ao estado normal."
    );
  }
}


// ============================================================
// VERIFICAR E RECUPERAR RC522
// ============================================================

void verificarRecuperarRC522() {
  if (millis() - ultimaVerificacaoRC522 < INTERVALO_VERIFICACAO_RC522) {
    return;
  }
  ultimaVerificacaoRC522 = millis();

  byte versao = rfid.PCD_ReadRegister(MFRC522::VersionReg);

  if (versao != 0x00 && versao != 0xFF) {
    falhasConsecutivasRC522 = 0;
    return;
  }

  falhasConsecutivasRC522++;
  Serial.print("[RFID] Falha de comunicacao com RC522. Versao: 0x");
  Serial.print(versao, HEX);
  Serial.print(" | consecutivas: ");
  Serial.println(falhasConsecutivasRC522);

  if (falhasConsecutivasRC522 < LIMITE_FALHAS_RC522) {
    return;
  }

  Serial.println("[RFID] Tentando recuperar RC522 sem reiniciar ESP32...");

  // O SPI e usado pelo RC522 somente no loop principal. A tarefa HTTP
  // nao acessa SPI, portanto a recuperacao fica restrita a este ponto.
  SPI.end();
  delay(20);
  SPI.begin();
  delay(20);

  rfid.PCD_Init();
  delay(50);
  rfid.PCD_SetAntennaGain(MFRC522::RxGain_max);

  byte versaoDepois = rfid.PCD_ReadRegister(MFRC522::VersionReg);
  Serial.print("[RFID] Versao apos recuperacao: 0x");
  Serial.println(versaoDepois, HEX);

  if (versaoDepois != 0x00 && versaoDepois != 0xFF) {
    Serial.println("[RFID] RC522 recuperado e pronto para novas tags.");
    falhasConsecutivasRC522 = 0;
  } else {
    Serial.println("[RFID] RC522 ainda sem resposta. Nova tentativa sera feita depois.");
    falhasConsecutivasRC522 = LIMITE_FALHAS_RC522 - 1;
  }
}


// ============================================================
// CONVERTER UID
// ============================================================

String uidParaString() {

  String uid = "";


  for (
    byte i = 0;
    i < rfid.uid.size;
    i++
  ) {

    if (
      rfid.uid.uidByte[i] < 0x10
    ) {

      uid += "0";
    }

    uid += String(
      rfid.uid.uidByte[i],
      HEX
    );
  }


  uid.toUpperCase();

  return uid;
}


// ============================================================
// MOSTRAR MOTIVO/ESTADO DO WI-FI
// ============================================================

void mostrarStatusWiFi() {
  wl_status_t status = WiFi.status();

  Serial.print("Status Wi-Fi (");
  Serial.print((int)status);
  Serial.print("): ");

  switch (status) {
    case WL_IDLE_STATUS:
      Serial.println("ocioso");
      break;
    case WL_NO_SSID_AVAIL:
      Serial.println("SSID nao encontrado");
      break;
    case WL_SCAN_COMPLETED:
      Serial.println("varredura concluida");
      break;
    case WL_CONNECTED:
      Serial.println("conectado");
      break;
    case WL_CONNECT_FAILED:
      Serial.println("falha de autenticacao/conexao");
      break;
    case WL_CONNECTION_LOST:
      Serial.println("conexao perdida");
      break;
    case WL_DISCONNECTED:
      Serial.println("desconectado");
      break;
    default:
      Serial.println("estado desconhecido");
      break;
  }
}


// ============================================================
// CONECTAR A UMA REDE
// ============================================================

bool conectarRede(const Rede& rede, int indice) {
  Serial.println();
  Serial.println("====================================");
  Serial.print("TENTANDO REDE: [");
  Serial.print(rede.ssid);
  Serial.println("]");
  Serial.println("====================================");

  // Mantem o radio ligado. Nao usar disconnect(true), pois
  // esse parametro desliga o Wi-Fi e pode atrapalhar a varredura.
  WiFi.mode(WIFI_STA);
  WiFi.disconnect(false, false);
  delay(300);
  WiFi.setSleep(false);

  if (!rede.enterprise) {
    Serial.println("Tipo: Wi-Fi comum");
    Serial.print("Conectando ao SSID: [");
    Serial.print(rede.ssid);
    Serial.println("]");
    WiFi.begin(rede.ssid, rede.senha);
  } else {
    Serial.println("Tipo: WPA2 Enterprise / PEAP");
    Serial.print("Identidade: ");
    Serial.println(rede.identidade);
    Serial.print("Usuario: ");
    Serial.println(rede.usuario);

    WiFi.begin(
      rede.ssid,
      WPA2_AUTH_PEAP,
      rede.identidade,
      rede.usuario,
      rede.senha
    );
  }

  unsigned long inicio = millis();
  unsigned long ultimoPonto = 0;

  while (WiFi.status() != WL_CONNECTED &&
         millis() - inicio < 20000UL) {
    delay(250);

    if (millis() - ultimoPonto >= 1000UL) {
      Serial.print(".");
      ultimoPonto = millis();
    }
  }

  Serial.println();

  if (WiFi.status() != WL_CONNECTED) {
    Serial.print("Falha ao conectar em ");
    Serial.println(rede.ssid);
    mostrarStatusWiFi();
    WiFi.disconnect(false, false);
    return false;
  }

  redeAtual = indice;

  Serial.println();
  Serial.println("************************************");
  Serial.println("WI-FI CONECTADO!");
  Serial.print("Rede: ");
  Serial.println(WiFi.SSID());
  Serial.print("IP: ");
  Serial.println(WiFi.localIP());
  Serial.print("RSSI: ");
  Serial.println(WiFi.RSSI());
  Serial.println("************************************");

  return true;
}


// ============================================================
// CONECTAR WI-FI
// ============================================================

bool conectarWiFi() {
  if (WiFi.status() == WL_CONNECTED) {
    return true;
  }

  Serial.println();
  Serial.println("====================================");
  Serial.println("INICIANDO CONEXAO WI-FI");
  Serial.println("====================================");

  // Garante que o radio esteja em modo cliente antes de tentar.
  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false);
  delay(300);

  // Faz a varredura apenas para diagnostico. Mesmo se falhar,
  // tentaremos as redes diretamente, sem depender do resultado.
  int quantidadeRedes = WiFi.scanNetworks(false, true);

  Serial.print("Resultado da varredura: ");
  Serial.println(quantidadeRedes);

  if (quantidadeRedes >= 0) {
    for (int j = 0; j < quantidadeRedes; j++) {
      Serial.print("Rede visivel: [");
      Serial.print(WiFi.SSID(j));
      Serial.print("] RSSI: ");
      Serial.println(WiFi.RSSI(j));
    }
    WiFi.scanDelete();
  } else {
    Serial.println("A varredura falhou; continuando com tentativas diretas.");
  }

  // Tenta todas as redes cadastradas na ordem do segredos.h.
  for (int i = 0; i < NUM_REDES; i++) {
    if (conectarRede(REDES[i], i)) {
      return true;
    }
  }

  Serial.println();
  Serial.println("ERRO: nenhuma rede Wi-Fi conectou.");
  mostrarStatusWiFi();
  return false;
}


// ============================================================
// AVISAR SERVIDOR ONLINE
// ============================================================

bool avisarOnline() {

  if (!conectarWiFi()) {

    return false;
  }


  WiFiClientSecure client;

  client.setInsecure();


  HTTPClient http;


  String url =
    String(SERVER_URL) +
    "/api/esp32/online";


  if (
    !http.begin(
      client,
      url
    )
  ) {

    Serial.println(
      "Erro ao iniciar HTTPS online."
    );

    return false;
  }


  http.setTimeout(
    HTTP_TIMEOUT_RFID
  );


  http.addHeader(
    "Content-Type",
    "application/json"
  );


  String body =
    String("{\"ip\":\"") +
    WiFi.localIP().toString() +
    "\"}";


  int codigo =
    http.POST(body);


  Serial.print(
    "Online HTTP: "
  );

  Serial.println(
    codigo
  );


  http.end();


  if (codigo > 0) {

    ultimoPing =
      millis();

    return true;
  }


  return false;
}


// ============================================================
// ENVIAR RFID
// ============================================================

bool tentarEnviarRFID(
  const String& uid
) {

  if (!conectarWiFi()) {

    return false;
  }


  WiFiClientSecure client;

  client.setInsecure();


  HTTPClient http;


  String url =
    String(SERVER_URL) +
    "/api/esp32/rfid";


  if (
    !http.begin(
      client,
      url
    )
  ) {

    Serial.println(
      "ERRO ao iniciar HTTPS RFID."
    );

    return false;
  }


  http.setTimeout(
    HTTP_TIMEOUT_RFID
  );


  http.addHeader(
    "Content-Type",
    "application/json"
  );


  String body =
    String("{\"uid\":\"") +
    uid +
    "\",\"leitor\":\"entrada\"}";


  Serial.println();

  Serial.println(
    "ENVIANDO RFID:"
  );

  Serial.println(
    body
  );


  int codigo =
    http.POST(body);


  Serial.print(
    "HTTP RFID: "
  );

  Serial.println(
    codigo
  );


  if (codigo > 0) {

    String resposta =
      http.getString();


    Serial.println(
      "Resposta:"
    );

    Serial.println(
      resposta
    );


    http.end();

    return true;
  }


  Serial.print(
    "Erro HTTP: "
  );

  Serial.println(
    http.errorToString(
      codigo
    )
  );


  http.end();

  return false;
}


// ============================================================
// ENVIAR RFID COM RETENTATIVA
// ============================================================

void enviarRFID(
  const String& uid
) {

  if (!conectarWiFi()) {

    Serial.println(
      "Sem Wi-Fi. RFID não enviado."
    );

    return;
  }


  bool sucesso =
    tentarEnviarRFID(uid);


  if (!sucesso) {

    Serial.println(
      "Tentando novamente em 2 segundos..."
    );


    delay(2000);


    sucesso =
      tentarEnviarRFID(uid);
  }


  if (!sucesso) {

    Serial.println(
      "Falha definitiva no envio RFID."
    );
  }
}


// ============================================================
// EXTRAIR STRING DO JSON
// ============================================================

String extrairStringJSON(
  const String& json,
  const String& chave
) {

  String procura =
    String("\"") +
    chave +
    "\"";


  int inicio =
    json.indexOf(procura);


  if (inicio < 0) {

    return "";
  }


  inicio =
    json.indexOf(
      ':',
      inicio
    );


  if (inicio < 0) {

    return "";
  }


  inicio++;


  while (
    inicio < (int)json.length()
    &&
    (
      json[inicio] == ' '
      ||
      json[inicio] == '"'
    )
  ) {

    inicio++;
  }


  int fim =
    json.indexOf(
      '"',
      inicio
    );


  if (fim < 0) {

    return "";
  }


  return json.substring(
    inicio,
    fim
  );
}


// ============================================================
// EXTRAIR NÚMERO DO JSON
// ============================================================

long extrairLongJSON(
  const String& json,
  const String& chave
) {

  String procura =
    String("\"") +
    chave +
    "\"";


  int inicio =
    json.indexOf(procura);


  if (inicio < 0) {

    return 0;
  }


  inicio =
    json.indexOf(
      ':',
      inicio
    );


  if (inicio < 0) {

    return 0;
  }


  inicio++;


  while (
    inicio < (int)json.length()
    &&
    (
      json[inicio] == ' '
      ||
      json[inicio] == '"'
    )
  ) {

    inicio++;
  }


  int fim = inicio;


  while (
    fim < (int)json.length()
    &&
    json[fim] >= '0'
    &&
    json[fim] <= '9'
  ) {

    fim++;
  }


  if (fim == inicio) {

    return 0;
  }


  return json.substring(
    inicio,
    fim
  ).toInt();
}


// ============================================================
// CONFIRMAR COMANDO
// ============================================================

bool confirmarComando(
  long id
) {

  if (!conectarWiFi()) {

    return false;
  }


  WiFiClientSecure client;

  client.setInsecure();


  HTTPClient http;


  String url =
    String(SERVER_URL) +
    "/api/esp32/comando/confirmar";


  if (
    !http.begin(
      client,
      url
    )
  ) {

    return false;
  }


  http.setTimeout(
    HTTP_TIMEOUT_COMANDO
  );


  http.addHeader(
    "Content-Type",
    "application/json"
  );


  String body =
    String("{\"id\":") +
    String(id) +
    "}";


  int codigo =
    http.POST(body);


  if (codigo > 0) {

    Serial.print(
      "Comando "
    );

    Serial.print(
      id
    );

    Serial.println(
      " confirmado no servidor."
    );


    http.end();

    return true;
  }


  Serial.println(
    "Não foi possível confirmar o comando."
  );


  http.end();

  return false;
}


// ============================================================
// CONSULTAR COMANDO DA TRAVA
// ============================================================

void consultarComando() {

  if (
    WiFi.status() != WL_CONNECTED
  ) {

    return;
  }


  WiFiClientSecure client;

  client.setInsecure();


  HTTPClient http;


  String url =
    String(SERVER_URL) +
    "/api/esp32/comando";


  if (
    !http.begin(
      client,
      url
    )
  ) {

    return;
  }


  http.setTimeout(
    HTTP_TIMEOUT_COMANDO
  );


  int codigo =
    http.GET();


  if (codigo <= 0) {

    http.end();

    return;
  }


  String resposta =
    http.getString();


  http.end();


  long id =
    extrairLongJSON(
      resposta,
      "id"
    );


  String tipo =
    extrairStringJSON(
      resposta,
      "tipo"
    );


  long tempo =
    extrairLongJSON(
      resposta,
      "tempo_liberacao_ms"
    );


  if (id <= 0) {

    return;
  }


  // O servidor pode enviar dois tipos de comando:
  // liberar_caixa = libera a trava pelo tempo configurado.
  // travar_caixa  = interrompe a abertura e retorna ao estado normal.
  if (
    tipo != "liberar_caixa" &&
    tipo != "travar_caixa"
  ) {

    return;
  }


  // ==========================================================
  // NOVO COMANDO
  // ==========================================================

  if (
    id != ultimoComandoExecutado
  ) {

    ultimoComandoExecutado =
      id;


    Serial.println();

    Serial.println(
      "=============================="
    );

    Serial.println(
      "NOVO COMANDO DA TRAVA"
    );

    Serial.print(
      "ID: "
    );

    Serial.println(
      id
    );

    Serial.print(
      "Tempo: "
    );

    Serial.println(
      tempo
    );

    Serial.println(
      "=============================="
    );


    if (tipo == "travar_caixa") {

      // Cancelamento recebido do site: fecha imediatamente.
      travaNormal();

      Serial.println(
        "CANCELAMENTO RECEBIDO: trava no estado normal."
      );

    } else {

      // tempo == 0: mantém a trava liberada até receber travar_caixa.
      liberarTrava(
        (unsigned long)tempo
      );
    }


    if (
      confirmarComando(id)
    ) {

      ultimoComandoConfirmado =
        id;
    }


    ultimaTentativaConfirmacao =
      millis();
  }


  // ==========================================================
  // SE EXECUTOU MAS NÃO CONFIRMOU
  // ==========================================================

  else if (
    id != ultimoComandoConfirmado
    &&
    millis() -
    ultimaTentativaConfirmacao
    >=
    INTERVALO_RECONFIRMACAO
  ) {

    if (
      confirmarComando(id)
    ) {

      ultimoComandoConfirmado =
        id;
    }


    ultimaTentativaConfirmacao =
      millis();
  }
}


// ============================================================
// TAREFA DE REDE (SEPARADA DA LEITURA RFID)
// ============================================================

void tarefaRede(void* parametro) {
  (void)parametro;

  unsigned long ultimaConsulta = 0;
  unsigned long ultimaTentativaPing = 0;
  const unsigned long INTERVALO_TENTATIVA_PING = 60000UL;
  bool onlineAvisado = false;

  for (;;) {
    // Reconecta e avisa o servidor sem bloquear o loop que lê as tags.
    if (WiFi.status() != WL_CONNECTED) {
      onlineAvisado = false;
      if (conectarWiFi()) {
        avisarOnline();
        onlineAvisado = true;
      }
    } else if (!onlineAvisado) {
      avisarOnline();
      onlineAvisado = true;
    }

    // Processa uma tag pendente. Mesmo que HTTP demore, o RC522 continua
    // lendo e colocando novas tags na fila no loop principal.
    MensagemRFID mensagem;
    if (filaRFID != nullptr && xQueueReceive(filaRFID, &mensagem, 0) == pdTRUE) {
      enviarRFID(String(mensagem.uid));
    }

    // Consulta comandos da trava em paralelo à leitura RFID.
    if (WiFi.status() == WL_CONNECTED &&
        millis() - ultimaConsulta >= INTERVALO_COMANDO) {
      ultimaConsulta = millis();
      consultarComando();
    }

    // Ping periódico do servidor.
    if (WiFi.status() == WL_CONNECTED &&
        millis() - ultimoPing >= INTERVALO_PING &&
        millis() - ultimaTentativaPing >= INTERVALO_TENTATIVA_PING) {
      // Mesmo se o servidor falhar, nao repetir a requisicao a cada ciclo.
      ultimaTentativaPing = millis();
      avisarOnline();
    }

    vTaskDelay(pdMS_TO_TICKS(10));
  }
}


// ============================================================
// SETUP
// ============================================================

void setup() {

  Serial.begin(115200);

  delay(1000);


  Serial.println();

  Serial.println(
    "===================================="
  );

  Serial.println(
    " INVENTÁRIO RFID"
  );

  Serial.println(
    " ESP32 + RC522 + TRAVA"
  );

  Serial.println(
    " TRAVA = GPIO 4"
  );

  Serial.println(
    " ABERTURA ATE LER TAG DO OBJETO"
  );

  Serial.println(
    "===================================="
  );


  // ==========================================================
  // TRAVA
  // ==========================================================

  // Define primeiro o nível de repouso no registrador de saída e
  // só depois habilita o pino como OUTPUT, reduzindo pulsos na inicialização.
  digitalWrite(
    TRAVA_PIN,
    TRAVA_ATIVA_LOW ? HIGH : LOW
  );

  pinMode(
    TRAVA_PIN,
    OUTPUT
  );

  travaNormal();


  Serial.println(
    "GPIO 4 configurado."
  );


  // ==========================================================
  // SPI
  // ==========================================================

  SPI.begin();


  // ==========================================================
  // RC522
  // ==========================================================

  rfid.PCD_Init();

  delay(100);


  rfid.PCD_SetAntennaGain(
    MFRC522::RxGain_max
  );


  byte versao =
    rfid.PCD_ReadRegister(
      MFRC522::VersionReg
    );


  Serial.print(
    "Versão RC522: 0x"
  );

  Serial.println(
    versao,
    HEX
  );


  if (
    versao == 0x00
    ||
    versao == 0xFF
  ) {

    Serial.println(
      "ATENÇÃO: RC522 não detectado corretamente."
    );

  } else {

    Serial.println(
      "RC522 detectado corretamente."
    );
  }


  // ==========================================================
  // FILA RFID E TAREFA DE REDE
  // ==========================================================

  filaRFID = xQueueCreate(10, sizeof(MensagemRFID));
  if (filaRFID == nullptr) {
    Serial.println("ERRO: nao foi possivel criar a fila RFID.");
  } else {
    BaseType_t criada = xTaskCreatePinnedToCore(
      tarefaRede,
      "TarefaRedeHTTP",
      12288,
      nullptr,
      1,
      &tarefaRedeHandle,
      0
    );

    if (criada != pdPASS) {
      Serial.println("ERRO: nao foi possivel iniciar a tarefa de rede.");
    }
  }

  Serial.println();
  Serial.println("SISTEMA PRONTO.");
  Serial.println("Leitura RFID independente da comunicacao HTTP.");
  Serial.println("Aproxime uma tag...");
}


// ============================================================
// LOOP PRINCIPAL - PRIORIDADE TOTAL PARA O RC522
// ============================================================

void loop() {
  // O temporizador da trava precisa ser atualizado em todas as voltas do loop,
  // mesmo quando nenhuma tag estiver presente no leitor.
  atualizarTrava();

  // Nenhuma chamada HTTP, espera de Wi-Fi ou consulta ao servidor aqui.
  // Assim, o RC522 continua sendo consultado mesmo quando o servidor demora.
  verificarRecuperarRC522();

  if (!rfid.PICC_IsNewCardPresent()) {
    taskYIELD();
    return;
  }

  if (!rfid.PICC_ReadCardSerial()) {
    taskYIELD();
    return;
  }

  String uid = uidParaString();

  // Evita reenviar a mesma tag enquanto ela permanece sobre o leitor.
  if (uid == ultimoUID &&
      millis() - ultimaLeitura < TEMPO_ANTI_DUPLICACAO) {
    rfid.PICC_HaltA();
    rfid.PCD_StopCrypto1();
    return;
  }

  ultimoUID = uid;
  ultimaLeitura = millis();

  Serial.println();
  Serial.println("==============================");
  Serial.println("TAG DETECTADA");
  Serial.print("UID: ");
  Serial.println(uid);
  Serial.print("Tamanho: ");
  Serial.print(rfid.uid.size);
  Serial.println(" bytes");
  Serial.println("==============================");

  // Coloca a leitura na fila. O envio HTTP será feito pela tarefa de rede.
  if (filaRFID != nullptr) {
    MensagemRFID mensagem = {};
    uid.toCharArray(mensagem.uid, sizeof(mensagem.uid));

    if (xQueueSend(filaRFID, &mensagem, 0) != pdTRUE) {
      Serial.println("AVISO: fila RFID cheia; esta leitura nao foi enfileirada.");
    } else {
      Serial.println("Leitura colocada na fila para envio ao servidor.");
    }
  } else {
    Serial.println("ERRO: fila RFID indisponivel.");
  }

  // Libera o cartão e encerra a transação SPI imediatamente.
  rfid.PICC_HaltA();
  rfid.PCD_StopCrypto1();

  delay(2);
}
