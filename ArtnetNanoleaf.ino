#include <Arduino.h>
#include <WiFi.h>
#include <HTTPClient.h>
#include <WiFiUdp.h>
#include <ESPmDNS.h>
#include <IRremote.hpp>

const char* ssid = "Big Booty Bitches";
const char* password = "19FRBRF69";
const char* nanoleaf_mdns_name = "Shapes-7C71";

// Static IP configuration
IPAddress local_IP(192, 168, 0, 200);     // ESP32 Static IP
IPAddress gateway(192, 168, 0, 1);        // Usually your router IP
IPAddress subnet(255, 255, 255, 0);       // Typical subnet mask

// DMX buffer (1-indexed: channel 1 = dmxData[0])
uint8_t dmxData[512] = {0};

WiFiUDP udp;
const int ARTNET_PORT = 6454;

#define NUM_PANELS 7
int panels[NUM_PANELS] = {56468, 35215, 13395, 52554, 46990, 18486, 31256};
int addresses[NUM_PANELS] = {1, 4, 7, 10, 13, 16, 19};
byte lastValues[NUM_PANELS][3];

#define SPEED_ADDR 21 // actually 22

#define IR_START_ADDR 22 // actually 23

#define IR_SEND_PIN 23

int dmxLast[6] = {0};

//POWER C1 C2 C3 C4 C5 C6 C7 LASER ROTATE- ROTATE+
int commands[11] = {0x45, 0xC, 0x18, 0x5E, 0x8, 0x1C, 0x5A, 0x42, 0x47, 0x52, 0x4A};

HTTPClient http;
IPAddress nanoleafIP;

int global_speed;

bool redOn, blueOn, greenOn, pwrOn, laserOn = false;
int rotation = 0;


unsigned long lastSendTime = 0;
const unsigned long sendInterval = 30; // ms

void process_dmx_data();

void sendArtPollReply() {
  uint8_t reply[239] = {0};
  memcpy(reply, "Art-Net", 7);
  reply[8] = 0x00; reply[9] = 0x21; // OpPollReply

  // Node IP
  IPAddress ip = WiFi.localIP();
  reply[10] = ip[0]; reply[11] = ip[1];
  reply[12] = ip[2]; reply[13] = ip[3];

  // Port
  reply[14] = ARTNET_PORT >> 8;
  reply[15] = ARTNET_PORT & 0xFF;

  // Firmware version
  reply[16] = 0; reply[17] = 1;

  // OEM (arbitrary)
  reply[18] = 0; reply[19] = 0;

  // UBEA version
  reply[20] = 0;

  // Status 1
  reply[21] = 0b11000000; // Indicator state

  // ESTA manufacturer code
  reply[22] = 0; reply[23] = 0;

  // Short name
  strcpy((char*)&reply[26], "ESP32 Node");

  // Long name
  strcpy((char*)&reply[44], "ESP32 Art-Net Receiver");

  // Number of ports
  reply[172] = 0; reply[173] = 1; // 1 port

  // Port type (output)
  reply[174] = 0x80;

  // Bind IP
  reply[190] = ip[0]; reply[191] = ip[1];
  reply[192] = ip[2]; reply[193] = ip[3];

  // Send back to the ArtPoll sender
  udp.beginPacket(udp.remoteIP(), ARTNET_PORT);
  udp.write(reply, sizeof(reply));
  udp.endPacket();

}

int scale_speed(int speed) {
  return map(speed, 0, 255, 0, 6);
}

char *build_command_body(bool changed[], byte newValues[][3]) {

  char animData[1024] = {0};
  int count = 0;

  for (int i = 0; i < NUM_PANELS; i++) {
    if (changed[i]) {
      char panelBuf[64];
      snprintf(panelBuf, sizeof(panelBuf), 
               "%d 1 %d %d %d %d %d ", 
               panels[i],
               newValues[i][0],           // R
               newValues[i][1],           // G
               newValues[i][2],           // B
               0,                         // W
               global_speed  // T (transition time)
      );
      strcat(animData, panelBuf);
      count++;
    }
  }

  if (count == 0) return NULL;


  char *json = (char *)malloc(1200);
  snprintf(json, 1200,
           "{\"write\" : {\"command\": \"display\",\"animType\": \"static\", "
           "\"animData\": \"%d %s\", \"loop\": false, \"palette\": []}}",
           count, animData);

  return json;
}

void beginNetwork() {
  /* Start the serial connection back to the computer so that we can log
    messages to the Serial Monitor. Lets set the baud rate to 115200. */
  Serial.begin(115200);

  http.setReuse(true);

  WiFi.mode(WIFI_STA);

  // Apply static IP
  if (!WiFi.config(local_IP, gateway, subnet)) {
    Serial.println("Static IP configuration failed.");
  }

  WiFi.begin(ssid, password);
  Serial.print("Connecting to Wi-Fi");
  while (WiFi.status() != WL_CONNECTED) {
    delay(500);
    Serial.print(".");
  }
  Serial.println("\nWi-Fi connected!");
  Serial.print("IP Address: ");
  Serial.println(WiFi.localIP());

  if (!MDNS.begin("esp32")) {
    Serial.println("Error starting mDNS");
    return;
  }

  // Query the Nanoleaf device by hostname
  nanoleafIP = MDNS.queryHost(nanoleaf_mdns_name);

  if (nanoleafIP) {
    Serial.print("Nanoleaf IP: ");
    Serial.println(nanoleafIP);
  } else {
    Serial.println("Device not found via mDNS");
  }

  // Start listening for ArtNet UDP packets
  udp.begin(ARTNET_PORT);
  Serial.println("Listening for ArtNet...");
  
}


void readArtnet() {
  int packetSize = udp.parsePacket();
  if (packetSize <= 0) return; // no packet

  uint8_t packetBuffer[530];
  udp.read(packetBuffer, packetSize);

  // Check for "Art-Net" header
  if (memcmp(packetBuffer, "Art-Net", 7) != 0) return;

  uint16_t opcode = packetBuffer[8] | (packetBuffer[9] << 8);

  // ---------- Handle ArtPoll ----------
  if (opcode == 0x2000) { // ArtPoll
    sendArtPollReply();
    return;
  }

  // ---------- Handle ArtDMX ----------
  if (opcode == 0x5000) { // ArtDMX
    uint8_t subnetUniverse = packetBuffer[14] & 0x0F; // low 4 bits = universe
    uint8_t net = packetBuffer[15];                   // net field
    uint16_t length = (packetBuffer[16] << 8) | packetBuffer[17];

    // Only process Net 0, Universe 0
    if (net == 0 && subnetUniverse == 0 && length <= 512) {
      memcpy(dmxData, packetBuffer + 18, length);

      process_dmx_data();
    }
  }
}

void sendCommand(int index) {
  IrSender.sendNEC(0x0, commands[index], 1);
}

void setup() {
  beginNetwork();

  IrSender.begin(IR_SEND_PIN);
}

void loop() {
  readArtnet();
}

int lastRGBCommand = -1;

void updateRGB() {
    if (!pwrOn) {
        if (lastRGBCommand != 0) { sendCommand(0); lastRGBCommand = 0; }
        return;
    }

    int cmd = -1;
    if (redOn && greenOn && blueOn) cmd = 7;
    else if (redOn && blueOn)       cmd = 6;
    else if (redOn && greenOn)      cmd = 5;
    else if (blueOn && greenOn)     cmd = 4;
    else if (redOn)                 cmd = 3;
    else if (greenOn)               cmd = 2;
    else if (blueOn)                cmd = 1;

    if (cmd != -1 && cmd != lastRGBCommand) {
        sendCommand(cmd);
        lastRGBCommand = cmd;
    }
}


void processIR() {
  for (int ch = IR_START_ADDR; ch < (IR_START_ADDR + 6); ch++) {
    int idx = ch - IR_START_ADDR;
    if (dmxData[ch] != dmxLast[idx]) {
      switch(idx) {
        case 0: redOn   = (dmxData[ch] == 255); break;
        case 1: greenOn = (dmxData[ch] == 255); break;
        case 2: blueOn  = (dmxData[ch] == 255); break;
        case 3:
          pwrOn = (dmxData[ch] == 255);
          break;
        case 4: // Laser momentary
          if (dmxData[ch] == 255 && !laserOn) {
              sendCommand(8);  // fire laser
              laserOn = true;
          } else if (dmxData[ch] < 255) {
              laserOn = false; // reset trigger
          }
          break;
        case 5: // Rotation
          if (dmxData[ch] == 0)        sendCommand(9);
          else if (dmxData[ch] == 255) sendCommand(10);
          break;
      }
      dmxLast[idx] = dmxData[ch];
    }
  }

  updateRGB();
}

void process_dmx_data() {

  unsigned long now = millis();
  if (now - lastSendTime < sendInterval) return; // skip until interval passes
  lastSendTime = now;
  
  bool changed[NUM_PANELS] = {false};
  byte newValues[NUM_PANELS][3];

  for (int i = 0; i < NUM_PANELS; i++) {
    byte r = dmxData[addresses[i] - 1];
    byte g = dmxData[addresses[i]];
    byte b = dmxData[addresses[i] + 1];

    newValues[i][0] = r;
    newValues[i][1] = g;
    newValues[i][2] = b;

    if (r != lastValues[i][0] || g != lastValues[i][1] ||
        b != lastValues[i][2]) {
      changed[i] = true;
    }
  }
  
  global_speed = scale_speed(dmxData[SPEED_ADDR]);

  processIR();

  char *json = build_command_body(changed, newValues);
  if (json) {
    http.begin("http://" + nanoleafIP.toString() + ":16021/api/v1/dIvE41amRIMwsTsnA787LN77aHC2fHSc/effects");
    http.PUT(json);
    http.end();

    // Save new values as last sent
    memcpy(lastValues, newValues, sizeof(lastValues));
    free(json);
  }

}

/* DMX Profile

Ch. 1 - Red (0-254 off, 255 on)
Ch. 2 - Green
Ch. 3 - Blue
Ch 4. - Power (0-254 nothing, 255 send once)
Ch 5. - Laser (0-254 nothing, 255 send once)
Ch 6. - Rotate (0-10 Rot -, 11-245 nothing, 246-255 Rot +)

*/
