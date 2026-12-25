#ifndef COMM_H
#define COMM_H
#include <string.h>

#ifndef ESPALTHERMA_COMM_NATIVE_TEST
#include <Arduino.h>
#include <HardwareSerial.h>
#endif
HardwareSerial MySerial(1);
#define SERIAL_CONFIG (SERIAL_8E1)
#define SERIAL_FLUSH_TX_ONLY false
#define SER_TIMEOUT 300 //leave 300ms for the machine to answer
#define REPLY_BUFFER_SIZE 64 //size of the buffers given to queryRegistry

// The Altherma HT read on its outdoor unit: registry 0x50 is the hydrobox's block, answered only to a query that
// carries the hydrobox's address (04 40 50 <address>). The survey learns the address from registry 0x40.
uint8_t x10aIndoorAddress = 0x01;

// Bytes dropped in front of a reply since the start (see queryRegistryUnlocked): each one is a glitch on the line.
uint32_t x10aStrayBytes = 0;

// The X10A link is shared by the polling task, the detection survey and the DebugSerial gateway.
// Recursive: the DebugSerial callback runs client.loop() while holding it, which can re-enter it.
SemaphoreHandle_t serialMutex = xSemaphoreCreateRecursiveMutex();
void serialLock() { xSemaphoreTakeRecursive(serialMutex, portMAX_DELAY); }
void serialUnlock() { xSemaphoreGiveRecursive(serialMutex); }

unsigned char getCRC(unsigned char *src, int len)
{
  unsigned char b = 0;
  for (int i = 0; i < len; i++)
  {
    b += src[i];
  }
  return ~b;
}

void logBuffer(unsigned char *buffer, size_t len)
{
  char bufflog[REPLY_BUFFER_SIZE * 5 + 1] = {0}; // "0x%02x " is 5 characters a byte (#595)
  if (len > REPLY_BUFFER_SIZE)
    len = REPLY_BUFFER_SIZE;
  for (size_t i = 0; i < len; i++)
  {
    snprintf(bufflog + i * 5, sizeof(bufflog) - i * 5, "0x%02x ", buffer[i]);
  }
  mqttSerial.print(bufflog);
}

int get_reply_len(char regID, char protocol='I')
{
  if (protocol == 'I')
  {
    // Backward compatible behavior. Actual length is dynamic and returned
    // on 3rd byte of the response.
    return 12;
  }
  else
  {
    // Protocol S has hard-coded values based on the requested registry
    switch (regID)
    {
      case 0x50:
        return 6;
      case 0x56:
        return 4;
      default:
        return 18;
    }
  }
}

// Sends a raw frame and collects the reply: until 100 ms pass without a byte, or firstByteMs without any.
// Used by the hot water target control (control.h).
size_t x10aExchange(const uint8_t *frame, size_t len, uint8_t *reply, size_t maxLen, unsigned long firstByteMs)
{
  serialLock();
  MySerial.flush(SERIAL_FLUSH_TX_ONLY);
  while (MySerial.available())
    MySerial.read(); // left over from an earlier exchange
  MySerial.write(frame, len);
  unsigned long start = millis(), last = start;
  size_t n = 0;
  bool echoSkipped = false;
  while (n < maxLen)
  {
    if (MySerial.available())
    {
      reply[n++] = MySerial.read();
      last = millis();
      if (n == 1 && reply[0] == 0xFF)
      {
        // As in queryRegistryUnlocked: a glitch on the line in front of the reply. No reply starts with 0xFF (a
        // command answers with its own letter, a refusal with 0x15, a registry with 0x40), and with it in front
        // the software id, the unit's counters and the targets were lost on a line where the registries were
        // read again (#732).
        n = 0;
        x10aStrayBytes++;
        continue;
      }
      if (!echoSkipped && n == len && memcmp(reply, frame, len) == 0)
      {
        echoSkipped = true; // our own frame, echoed by a bidirectional level shifter (#585)
        n = 0;
      }
      continue;
    }
    if (n == 0 ? millis() - start >= firstByteMs : millis() - last >= 100)
      break;
    delay(1);
  }
  serialUnlock();
  return n;
}

bool queryRegistryUnlocked(char regID, unsigned char *buffer, char protocol);

bool queryRegistry(char regID, unsigned char *buffer, char protocol='I')
{
  serialLock();
  bool ok = queryRegistryUnlocked(regID, buffer, protocol);
  serialUnlock();
  return ok;
}

bool queryRegistryUnlocked(char regID, unsigned char *buffer, char protocol)
{

  //preparing command:
  unsigned char prep[] = {0x03, 0x40, regID, 0x00, 0x00};
  prep[3] = getCRC(prep, 3);
  int queryLength = 4;

  if (protocol == 'I' && (uint8_t)regID == 0x50)
  {
    // no protocol I definition reads 0x50 but the Altherma HT outdoor unit's: its hydrobox block, by address
    prep[0] = 0x04;
    prep[3] = x10aIndoorAddress;
    prep[4] = getCRC(prep, 4);
    queryLength = 5;
  }

  if (protocol == 'S')
  {
    prep[0] = 0x02;
    prep[1] = regID;
    prep[2] = getCRC(prep, 2);
    prep[3] = 0;
    queryLength = 3;
  }

  mqttSerial.printf("Querying register 0x%02x... ", regID);
  //Sending command to serial
  MySerial.flush(SERIAL_FLUSH_TX_ONLY); //Prevent possible pending info on the read
  MySerial.write((uint8_t*) prep, queryLength);
  ulong start = millis();

  int len = 0;
  int replyLen = get_reply_len(regID, protocol);
  bool echoSkipped = false;
  int stray = 0;

  while ((len < replyLen) && (millis() - start < SER_TIMEOUT))
  {
    if (!MySerial.available())
    {
      delay(1); //let other tasks run while the bytes arrive (the UART buffers them)
      continue;
    }
    if (len >= REPLY_BUFFER_SIZE)
    {
      mqttSerial.printf("ERR: Reply of register 0x%02x too long (%d bytes)\n", regID, replyLen);
      delay(500);
      return false;
    }
    buffer[len++] = MySerial.read();
    if (protocol == 'I' && len == 1 && buffer[0] == 0xFF)
    {
      // A glitch on the idle line reads as 0xFF (a start bit and nothing after it). No protocol I reply starts with
      // it (0x40), nor the error reply (0x15), nor our own query handed back (0x03, 0x04): dropped, so that the reply
      // right behind it is read as it is. One such byte shifted the whole frame: the registry was taken for the
      // length, and a complete, valid reply ended as a CRC error, a timeout or "too long" (#732). The CRC still
      // decides whether the frame is good.
      len = 0;
      stray++;
      x10aStrayBytes++;
      continue;
    }
    if (!echoSkipped && len == queryLength && memcmp(buffer, prep, queryLength) == 0)
    {
      // A bidirectional level shifter hands our own query back before the reply (#585): drop it
      echoSkipped = true;
      len = 0;
      replyLen = get_reply_len(regID, protocol);
      continue;
    }
    if (protocol == 'I' && len == 3)
    {
      // Override reply length with the actual one (not counting already read bytes, see doc/Daikin I protocol.md)
      replyLen = buffer[2] + 2;
    }
    // Error reply common to both protocols
    if (len == 2 && buffer[0] == 0x15 && buffer[1] == 0xea)
    {
      // HP didn't understand the command
      mqttSerial.printf("Error 0x15 0xEA returned from HP\n");
      delay(500);
      return false;
    }
  }
  // The final byte may complete the frame exactly at the deadline. Decide from the received length,
  // not a second clock comparison; never ask getCRC() to inspect an empty/incomplete response.
  if (len != replyLen || len < 2)
  {
    if (len == 0)
    {
      mqttSerial.printf("Time out! Check connection\n");
    }
    else
    {
      mqttSerial.printf("ERR: Time out on register 0x%02x! got %d/%d bytes\n", regID, len, replyLen);
      logBuffer(buffer, len);
    }
    delay(500);
    return false;
  }
  logBuffer(buffer, len);
  if (stray)
    mqttSerial.printf("(%d stray 0xff dropped before the reply: noise on the line) ", stray);
  if (getCRC(buffer, len - 1) != buffer[len - 1])
  {
    mqttSerial.printf("ERROR: Wrong CRC on register 0x%02x. Calculated 0x%2x but got 0x%2x\nBuffer: ",regID, getCRC(buffer, len - 1), buffer[len - 1]);
    logBuffer(buffer,len);
    return false;
  }
  else
  {
    Serial.println(".. CRC OK!");
    return true;
  }
}

#endif // COMM_H
