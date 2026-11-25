/*
  To upload through terminal you can use: curl -F "image=@firmware.bin" xxx.xxx.xxx.xxx/update
*/

#include <HaLow.h>
#include <HalowClient.h>
#include <WebServer.h>
#include <Update.h>

#define HALOW_REGION     "US"
#define HALOW_AP_SSID    "HaLow-AP"
#define HALOW_PASSWORD   "heltec.org"

WebServer server(80);
const char* serverIndex = "<form method='POST' action='/update' enctype='multipart/form-data'><input type='file' name='update'><input type='submit' value='Update'></form>";

void setup(void) {
  Serial.begin(115200);
  Serial.println("web update example");
  
#ifdef HT_RC3268
  //enable WiFiHalow LDO
  pinMode(HALOW_LDO_CTRL,OUTPUT);
  digitalWrite(HALOW_LDO_CTRL,HALOW_LDO_ENABLE);
#endif

  // Optional AP radio parameters. Uncomment as needed.
  // WARNING: setDutyCycle() is for TESTING ONLY. The configured duty cycle must
  // comply with local regulatory requirements (e.g. ETSI/EU).
  // HaLow.setDutyCycle(1000);          // 1/100 %, 1000 = 10.00 %
  HaLow.init(HALOW_REGION);
  HaLow.begin(HALOW_AP_SSID, HALOW_PASSWORD);

  while (HaLow.status() != WL_CONNECTED) {
    delay(500);
    Serial.print(".");
  }

  Serial.println("");
  Serial.println("HaLow connected!");
  Serial.print("IP address: ");
  Serial.println(HaLow.localIP());
  Serial.print("Mac Address: ");
  Serial.println(HaLow.macAddress());
  Serial.print("Subnet Mask: ");
  Serial.println(HaLow.subnetMask());
  Serial.print("Gateway IP: ");
  Serial.println(HaLow.gatewayIP());
  Serial.print("DNS: ");
  Serial.println(HaLow.dnsIP());
  
  server.on("/", HTTP_GET, []() {
    server.sendHeader("Connection", "close");
    server.send(200, "text/html", serverIndex);
  });
  server.on("/update", HTTP_POST, []() {
    server.sendHeader("Connection", "close");
    server.send(200, "text/plain", (Update.hasError()) ? "FAIL" : "OK");
    ESP.restart();
  }, []() {
    HTTPUpload& upload = server.upload();
    if (upload.status == UPLOAD_FILE_START) {
      Serial.setDebugOutput(true);
      Serial.printf("Update: %s\n", upload.filename.c_str());
      if (!Update.begin()) { //start with max available size
        Update.printError(Serial);
      }
    } else if (upload.status == UPLOAD_FILE_WRITE) {
      if (Update.write(upload.buf, upload.currentSize) != upload.currentSize) {
        Update.printError(Serial);
      }
    } else if (upload.status == UPLOAD_FILE_END) {
      if (Update.end(true)) { //true to set the size to the current progress
        Serial.printf("Update Success: %u\nRebooting...\n", upload.totalSize);
      } else {
        Update.printError(Serial);
      }
      Serial.setDebugOutput(false);
    } else {
      Serial.printf("Update Failed Unexpectedly (likely broken connection): status=%d\n", upload.status);
    }
  });
  server.begin();
  Serial.print("Ready! Open http://");
  Serial.print(HaLow.localIP());
  Serial.println(" in your browser\n");
}

uint32_t t=0;
void loop(void) {
  server.handleClient();
  delay(2);//allow the cpu to switch to other tasks
  if( (millis() - t)>5000)
  {
    t=millis();
    if(HaLow.status() != WL_CONNECTED)
    {
      digitalWrite(LED_BUILTIN,0);
    }
    else
    {
      Serial.printf("[time %u s] halow rssi %d\r\n",millis()/1000,HaLow.RSSI());
      digitalWrite(LED_BUILTIN,1);
    }
  }
}
