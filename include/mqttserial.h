#ifndef mqttSerial_h
#define mqttSerial_h
#include "Stream.h"
#include <PubSubClient.h>
#if defined(ARDUINO_M5Stick_C_Plus2) || defined(ARDUINO_M5Stick_C_Plus) || defined(ARDUINO_M5Stick_C) || defined(ARDUINO_M5Stack_Tough) || defined(ARDUINO_M5Stick_S3)
#include <M5Unified.h>
#endif
#include "config.h"
#include "logbuf.h"
#include "stage.h"

extern bool display_sleeping; // main.cpp: the M5 screen went dark after its 30 s

// Log stream: written to Serial right away, and queued for MQTT (espaltherma/log) and the M5 screen.
// The queue is drained by the main loop, so logging is safe from any task.
class MQTTSerial: public Stream
{
private:
    /* data */
    PubSubClient* _client = nullptr;
    char _topic[64];
    LogRing _ring;
public:
    inline void begin(PubSubClient* client,const char* topic){
    _client=client;
    strcpy(_topic,topic);
    };

    inline size_t write(uint8_t){return 0;};
    size_t write(const uint8_t *buffer, size_t size);
    inline int available(void){return _client->connected();};
    inline int availableForWrite(void){return 0;};
    inline int peek(void){return 0;};
    inline int read(void){return 0;};
    inline void flush(void){};
    inline size_t write(const char * s)
    {
        return write((uint8_t*) s, strlen(s));
    }
    inline size_t write(unsigned long n)
    {
        return write((uint8_t) n);
    }
    inline size_t write(long n)
    {
        return write((uint8_t) n);
    }
    inline size_t write(unsigned int n)
    {
        return write((uint8_t) n);
    }
    inline size_t write(int n)
    {
        return write((uint8_t) n);
    }


    // Forwards the queued log chunks to the screen and MQTT. Call from the main loop only.
    void drain();

    // Also receives every chunk drained (web interface log)
    void (*onChunk)(const char *chunk, size_t len) = nullptr;

    MQTTSerial();
    ~MQTTSerial();
};

MQTTSerial mqttSerial;

MQTTSerial::MQTTSerial()
{
}
size_t MQTTSerial::write(const uint8_t *buffer, size_t size)
{
    if (!config.disableLogMessages){
        Serial.write(buffer,size);
#ifdef SECOND_CONSOLE
        SECOND_CONSOLE.write(buffer,size);
#endif
    }
    _ring.push(buffer, size);
    return size;
}

void MQTTSerial::drain()
{
    char chunk[LogRing::MAX_CHUNK + 1];
    size_t len;
    if (mqttDiscoverySending())
        return; // the lines wait in the queue for the end of that message
    while ((len = _ring.pop(chunk, sizeof(chunk))) > 0)
    {
#if defined(ARDUINO_M5Stick_C) || defined(ARDUINO_M5Stack_Tough) || defined(ARDUINO_M5Stick_S3)
        // Not while the screen sleeps: the log was drawn on it all the same, at every query of the heat pump, for
        // nobody to see. That is display traffic next to the serial port's pins on the small boards (#732).
        if (!display_sleeping)
        {
            if (M5.Lcd.getCursorY()+13>M5.Lcd.height()){
                M5.Lcd.fillScreen(TFT_BLACK);
                M5.Lcd.setCursor(0,0);
            }
            M5.Lcd.print(chunk);
        }
#endif
        if (!config.disableLogMessages && !mqttWriteFailed && _client!=nullptr &&_client->connected()){ // connected over WiFi or Ethernet
            bool fits = MQTT_MAX_HEADER_SIZE + 2 + strlen(_topic) + len <= _client->getBufferSize();
            // a line the connection has no room for is not sent (mqttguard.h): it stays in the web interface's log
            if (fits && mqttFlowOpen() && !_client->publish(_topic,(const uint8_t*)chunk,len))
                mqttWriteFailed = true; // the broker does not take data: stop here (see stage.h)
        }
        if (onChunk != nullptr){
            onChunk(chunk, len);
        }
    }
}

MQTTSerial::~MQTTSerial()
{
}

#endif