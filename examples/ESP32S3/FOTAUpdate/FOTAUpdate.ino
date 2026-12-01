#include <Arduino.h>
#include <ModemAT.h>
#include <ModemPower.h>
#include <MD5Builder.h>
#include <esp_ota_ops.h>
#include <esp_err.h>
#include <ctype.h>
#include <stdio.h>
#include <string.h>
#include "FtpDownloadParser.h"

// ESP32S3 Dev Module; explicit UART2 pins for the CZ-N706B modem.
static const unsigned long PC_BAUD = 115200;
static const unsigned long MODEM_BAUD = 115200;
static const uint8_t ON_OFF = 2;
static const uint8_t LDO_EN = 1;
static const int8_t MODEM_RX_PIN = 37;
static const int8_t MODEM_TX_PIN = 38;

static HardwareSerial MDMSerial(2); // Use ESP32-S3 UART2.

static const unsigned long SERIAL_WAIT_MS = 2000;
static const unsigned long LDO_START_DELAY_MS = 100;
static const unsigned long POWER_ON_HIGH_MS = 1100;
static const unsigned long POWER_OFF_HIGH_MS = 3100;
static const unsigned long POWER_KEY_RELEASE_DELAY_MS = 100;
static const unsigned long POWER_ON_RX_DRAIN_TIMEOUT_MS = 500;
static const unsigned long POWER_ON_RX_DRAIN_QUIET_MS = 20;
static const unsigned long BOOT_TIMEOUT_MS = 20000;
static const unsigned long AT_TIMEOUT_MS = 1500;
static const unsigned long QUIET_MS = 100;
static const unsigned long POWER_AT_RETRY_MS = 1000;
static const unsigned long POWER_OFF_CONFIRM_MS = 10000;
static const unsigned long POWER_OFF_SILENCE_MS = 3000;
static const unsigned int POWER_OFF_MIN_PROBES = 3;

static const ModemPowerConfig POWER_CONFIG = {
    ON_OFF,
    LDO_EN,
    LDO_START_DELAY_MS,
    POWER_ON_HIGH_MS,
    POWER_OFF_HIGH_MS,
    POWER_KEY_RELEASE_DELAY_MS,
    POWER_ON_RX_DRAIN_TIMEOUT_MS,
    POWER_ON_RX_DRAIN_QUIET_MS,
    AT_TIMEOUT_MS,
    BOOT_TIMEOUT_MS,
    POWER_AT_RETRY_MS,
    POWER_OFF_CONFIRM_MS,
    POWER_OFF_SILENCE_MS,
    POWER_OFF_MIN_PROBES
};

// Configure these values before running. FTP credentials are never printed.
static const char APN[] = "simplio.apn";
static const char FTP_HOST[] = "YOUR_FTP_HOST";
static const uint16_t FTP_PORT = 21;
static const char FTP_USER[] = "YOUR_FTP_USER";
static const char FTP_PASSWORD[] = "YOUR_FTP_PASSWORD";
static const char FIRMWARE_PATH[] = "/esp32s3/fw.bin";
static const char SIZE_PATH[] = "/esp32s3/fw.bin.size";
static const char MD5_PATH[] = "/esp32s3/fw.bin.md5";
static const unsigned long QUERY_TIMEOUT_MS = 5000;
static const unsigned long REGISTER_TIMEOUT_MS = 180000;
static const unsigned long LINK_TIMEOUT_MS = 60000;
static const unsigned long POLL_INTERVAL_MS = 2000;
static const unsigned long FTP_CONTROL_TIMEOUT_MS = 60000;
static const unsigned long FTP_LOGIN_TIMEOUT_MS = 60000;
static const unsigned int FTP_LOGIN_MAX_ATTEMPTS = 5;
static const unsigned int METADATA_MAX_ATTEMPTS = 5;
static const unsigned int FTP_SESSION_MAX_ATTEMPTS = 3;
static const unsigned long FTP_SESSION_RETRY_DELAY_MS = 2000;
static const unsigned long METADATA_RETRY_DELAY_MS = 2000;
static const unsigned long PROGRESS_INTERVAL_MS = 1000;
static const size_t PROGRESS_LOG_BYTES = 96;
static const unsigned long FTP_LOGIN_RETRY_DELAY_MS = 2000;
static const unsigned long FTP_WAIT_LOG_INTERVAL_MS = 5000;
static const size_t WAIT_LOG_BYTES = 128;
static const unsigned long RX_IDLE_TIMEOUT_MS = 15000;
static const unsigned long RESPONSE_QUIET_MS = 100;
static const unsigned long TRANSFER_TIMEOUT_MS = 1800000;
static const size_t READ_CHUNK_BYTES = 1024;
static const size_t UART_RX_BUFFER_BYTES = 65536;
static const unsigned long MCU_RESTART_DELAY_MS = 1000;
static const size_t COMMAND_BUFFER_BYTES = 384;
static const size_t VALUE_BUFFER_BYTES = 192;
static const size_t CONTROL_TRACE_BYTES = 512;
static const size_t FTP_DIAG_CONTROL_BYTES = 512;
static const size_t FTP_DIAG_HEX_ROW_BYTES = 16;
static const size_t MAX_ARGUMENT_BYTES = 80;
static const size_t MAX_PATH_BYTES = 120;
static const size_t SIZE_TEXT_MAX_BYTES = 12;
static const size_t MD5_TEXT_MAX_BYTES = 34;
static const size_t MAX_FIRMWARE_BYTES = 16UL * 1024UL * 1024UL;

// The firmware streams into the inactive OTA slot. No PSRAM or full image buffer.
static uint8_t receiveBuffer[READ_CHUNK_BYTES];
static char commandBuffer[COMMAND_BUFFER_BYTES];
static char controlLine[VALUE_BUFFER_BYTES];
static size_t controlLength = 0;
static bool responseReady = true;
static bool rawStarted = false;
static bool ftpLoggedIn = false;
static bool otaStarted = false;
static bool dataDisconnectRecovery = false;
static esp_ota_handle_t otaHandle = 0;
static const esp_partition_t *otaPartition = NULL;
static esp_err_t otaError = ESP_OK;
static size_t otaWrittenBytes = 0;
static size_t otaExpectedBytes = 0;
static unsigned int progressPercent = 0;
static unsigned long lastProgressMs = 0;

static bool validArgument(const char *text, size_t limit, bool allowEmpty) {
    size_t length = strlen(text);
    if ((!allowEmpty && length == 0) || length > limit) {
        return false;
    }
    for (size_t index = 0; index < length; ++index) {
        unsigned char value = (unsigned char)text[index];
        if (value < 33 || value > 126 || value == ',' || value == '"' || value == '\\') {
            return false;
        }
    }
    return true;
}

static bool settingsValid() {
    if (!validArgument(APN, MAX_ARGUMENT_BYTES, false) ||
        !validArgument(FTP_HOST, MAX_ARGUMENT_BYTES, false) ||
        !validArgument(FTP_USER, MAX_ARGUMENT_BYTES, true) ||
        !validArgument(FTP_PASSWORD, MAX_ARGUMENT_BYTES, true) ||
        !validArgument(FIRMWARE_PATH, MAX_PATH_BYTES, false) ||
        !validArgument(SIZE_PATH, MAX_PATH_BYTES, false) ||
        !validArgument(MD5_PATH, MAX_PATH_BYTES, false) || FTP_PORT == 0 ||
        !strncmp(FTP_HOST, "YOUR_", 5) || !strncmp(FTP_USER, "YOUR_", 5) ||
        !strncmp(FTP_PASSWORD, "YOUR_", 5)) {
        Serial.println("[ERROR] Set valid FTP host, account, paths and APN before running.");
        return false;
    }
    return true;
}

static bool commandFits(int length) {
    if (length < 0 || (size_t)length >= sizeof(commandBuffer)) {
        Serial.println("[ERROR] AT command exceeds command buffer capacity.");
        return false;
    }
    return true;
}

static bool execute(const char *command, unsigned long timeoutMs) {
    ModemATResult result = ModemAT_execute(command, NULL, timeoutMs);
    ModemAT_reportResult(result);
    return result == MODEM_AT_OK;
}

static bool query(const char *command, const char *prefix, char *value, size_t capacity) {
    ModemATResult result = ModemAT_execute(command, prefix, QUERY_TIMEOUT_MS);
    ModemAT_reportResult(result);
    return result == MODEM_AT_OK &&
        ModemAT_copyResponseValue(value, capacity) == MODEM_AT_VALUE_OK;
}

static void waitWithUrc(unsigned long durationMs) {
    unsigned long start = millis();
    while ((unsigned long)(millis() - start) < durationMs) {
        ModemAT_pollIdle();
        delay(1);
    }
}

static bool readIp(bool *connected) {
    char value[VALUE_BUFFER_BYTES];
    char ip[48];
    unsigned int state = 0;
    unsigned int a = 0;
    unsigned int b = 0;
    unsigned int c = 0;
    unsigned int d = 0;
    char extra = 0;
    if (!query("AT+XIIC?", "+XIIC:", value, sizeof(value)) ||
        sscanf(value, " %u,%47s %c", &state, ip, &extra) != 2 || state > 1 ||
        sscanf(ip, "%u.%u.%u.%u%c", &a, &b, &c, &d, &extra) != 4 ||
        a > 255 || b > 255 || c > 255 || d > 255) {
        return false;
    }
    *connected = state == 1 && (a || b || c || d);
    if (*connected) {
        Serial.printf("[STATE] Data link connected, IP: %s\n", ip);
    }
    return true;
}

static bool prepareNetwork() {
    char value[VALUE_BUFFER_BYTES];
    if (!query("AT+CPIN?", "+CPIN:", value, sizeof(value)) || strcmp(value, "READY")) {
        return false;
    }
    if (!commandFits(snprintf(commandBuffer, sizeof(commandBuffer),
        "AT+CGDCONT=1,\"IP\",\"%s\"", APN)) || !execute(commandBuffer, QUERY_TIMEOUT_MS)) {
        return false;
    }
    unsigned long start = millis();
    bool registered = false;
    while ((unsigned long)(millis() - start) < REGISTER_TIMEOUT_MS) {
        unsigned int mode = 0;
        unsigned int status = 0;
        char extra = 0;
        if (!query("AT+CEREG?", "+CEREG:", value, sizeof(value)) ||
            sscanf(value, " %u,%u %c", &mode, &status, &extra) != 2) {
            return false;
        }
        if (status == 1 || status == 5) {
            registered = true;
            break;
        }
        if (status == 3) {
            Serial.println("[ERROR] Network registration denied.");
            return false;
        }
        waitWithUrc(POLL_INTERVAL_MS);
    }
    if (!registered) {
        Serial.println("[ERROR] Network registration timeout.");
        return false;
    }
    bool connected = false;
    if (!readIp(&connected)) {
        return false;
    }
    if (connected) {
        return true;
    }
    if (!execute("AT+XIIC=1", LINK_TIMEOUT_MS)) {
        return false;
    }
    start = millis();
    while ((unsigned long)(millis() - start) < LINK_TIMEOUT_MS) {
        if (!readIp(&connected)) {
            return false;
        }
        if (connected) {
            return true;
        }
        waitWithUrc(POLL_INTERVAL_MS);
    }
    Serial.println("[ERROR] IP confirmation timeout.");
    return false;
}

static bool sendRawCommand(const char *command, bool secret) {
    if (!responseReady) {
        Serial.println("[ERROR] Unresolved receive boundary; next command blocked.");
        return false;
    }
    Serial.println(secret ? "[TX] AT+FTPLOGIN=<credentials hidden>" : "[TX]");
    if (!secret) {
        Serial.println(command);
    }
    responseReady = false;
    size_t length = strlen(command);
    if (MDMSerial.write((const uint8_t *)command, length) != length ||
        MDMSerial.write((const uint8_t *)"\r\n", 2) != 2) {
        Serial.println("[ERROR] UART command write incomplete.");
        return false;
    }
    return true;
}

// Report only between complete lines, and never wait for PC TX buffer space.
static void reportFtpWait(unsigned long start, bool commandOk, bool loginResult,
    unsigned long *lastReport) {
    unsigned long now = millis();
    if ((unsigned long)(now - *lastReport) < FTP_WAIT_LOG_INTERVAL_MS) {
        return;
    }
    char line[WAIT_LOG_BYTES];
    int length = snprintf(line, sizeof(line),
        "[FTP WAIT] elapsed=%lu ms | commandOK=%u | loginResult=%u\n",
        (unsigned long)(now - start), (unsigned int)commandOk, (unsigned int)loginResult);
    if (length <= 0 || (size_t)length >= sizeof(line) || Serial.availableForWrite() < length) {
        return;
    }
    if (Serial.write((const uint8_t *)line, (size_t)length) == (size_t)length) {
        *lastReport = now;
    }
}

// Receive without PC logging inside partial control lines.
static bool rawControl(const char *command, const char *prefix, char *value,
    size_t capacity, bool secret = false, unsigned long timeoutMs = FTP_CONTROL_TIMEOUT_MS,
    bool waitForQuiet = true, bool acceptFinalError = false) {
    if (!sendRawCommand(command, secret)) {
        return false;
    }
    bool finalOk = false;
    bool haveValue = prefix == NULL;
    char trace[CONTROL_TRACE_BYTES] = {};
    size_t traceLength = 0;
    unsigned long start = millis();
    unsigned long lastRx = start;
    unsigned long lastReport = start;
    while ((unsigned long)(millis() - start) < timeoutMs) {
        int byte = ModemAT_rawRead();
        if (byte < 0) {
            if (finalOk && haveValue && controlLength == 0 &&
                (!waitForQuiet || (unsigned long)(millis() - lastRx) >= RESPONSE_QUIET_MS)) {
                responseReady = true;
                if (!secret && traceLength > 0) {
                    Serial.printf("[CONTROL RX]\n%s", trace);
                }
                return true;
            }
            if (secret && controlLength == 0) {
                reportFtpWait(start, finalOk, haveValue, &lastReport);
            }
            delay(1);
            continue;
        }
        lastRx = millis();
        if (byte == '\r' || byte == '\n') {
            if (controlLength == 0) {
                continue;
            }
            controlLine[controlLength] = '\0';
            if (!secret && traceLength + controlLength + 2 < sizeof(trace)) {
                memcpy(trace + traceLength, controlLine, controlLength);
                traceLength += controlLength;
                trace[traceLength] = '\n';
                ++traceLength;
                trace[traceLength] = '\0';
            }
            bool finalError = !strcmp(controlLine, "ERROR") ||
                !strncmp(controlLine, "+CME ERROR:", 11) ||
                !strncmp(controlLine, "+CMS ERROR:", 11);
            if (finalError && acceptFinalError) {
                if (prefix != NULL) {
                    value[0] = '\0';
                    haveValue = true;
                }
                finalOk = true;
                controlLength = 0;
                continue;
            }
            if (finalError || !strcmp(controlLine, "+PBREADY")) {
                break;
            }
            if (!strcmp(controlLine, "OK")) {
                finalOk = true;
            } else if (prefix != NULL && !strncmp(controlLine, prefix, strlen(prefix))) {
                const char *text = controlLine + strlen(prefix);
                while (*text == ' ') {
                    ++text;
                }
                if (strlen(text) >= capacity) {
                    break;
                }
                memcpy(value, text, strlen(text) + 1);
                haveValue = true;
            }
            controlLength = 0;
            continue;
        }
        if (byte < 32 || byte > 126 || controlLength + 1 >= sizeof(controlLine)) {
            break;
        }
        controlLine[controlLength] = (char)byte;
        ++controlLength;
    }
    if (secret && finalOk && !haveValue) {
        Serial.println("[ERROR] FTP command accepted, but the login result is still missing.");
        Serial.println("[INFO] No next command is sent while the login outcome is unresolved.");
    } else {
        Serial.println("[ERROR] Control response failed or timed out; further commands blocked.");
    }
    Serial.printf("[CONTROL DIAG] finalOK=%u, expectedValue=%u, partialBytes=%lu.\n",
        (unsigned int)finalOk, (unsigned int)haveValue, (unsigned long)controlLength);
    if (!secret && traceLength > 0) {
        Serial.printf("[CONTROL RX]\n%s", trace);
    }
    if (!secret && controlLength > 0) {
        controlLine[controlLength] = '\0';
        Serial.printf("[CONTROL PARTIAL] %s\n", controlLine);
    }
    return false;
}

static bool logoutBeforeLogin() {
    char value[VALUE_BUFFER_BYTES];
    Serial.println("[STATE] Clearing previous FTP session; accepting final OK or ERROR.");
    if (!rawControl("AT+FTPLOGOUT", NULL, value, sizeof(value), false,
        FTP_CONTROL_TIMEOUT_MS, true, true)) {
        return false;
    }
    ftpLoggedIn = false;
    return true;
}

static bool loginFtpOnce() {
    if (!logoutBeforeLogin()) {
        return false;
    }
    if (!commandFits(snprintf(commandBuffer, sizeof(commandBuffer),
        "AT+FTPLOGIN=%s,%u,%s,%s,0", FTP_HOST, (unsigned int)FTP_PORT,
        FTP_USER, FTP_PASSWORD))) {
        return false;
    }
    Serial.printf("[STATE] Waiting up to %lu ms for FTP login response.\n",
        FTP_LOGIN_TIMEOUT_MS);
    char login[VALUE_BUFFER_BYTES] = {};
    bool received = rawControl(commandBuffer, "+FTPLOGIN:", login, sizeof(login), true,
        FTP_LOGIN_TIMEOUT_MS, true, true);
    size_t length = strlen(login);
    while (length > 0 && isspace((unsigned char)login[length - 1])) {
        --length;
        login[length] = '\0';
    }
    if (!received || strcmp(login, "User logged in")) {
        if (received) {
            Serial.printf("[FTP LOGIN RESULT] %s\n", login[0] ? login : "Final ERROR");
        }
        Serial.println("[FAIL] FTP login success was not confirmed.");
        return false;
    }
    ftpLoggedIn = true;
    Serial.println("[STATE] FTP command OK and User logged in confirmed; starting download.");
    return true;
}

static bool loginFtp() {
    for (unsigned int attempt = 1; attempt <= FTP_LOGIN_MAX_ATTEMPTS; ++attempt) {
        Serial.printf("[FTP LOGIN] Attempt %u/%u.\n", attempt, FTP_LOGIN_MAX_ATTEMPTS);
        if (loginFtpOnce()) {
            return true;
        }
        if (!responseReady) {
            Serial.println("[FAIL] Login retry blocked by unresolved response boundary.");
            return false;
        }
        if (attempt < FTP_LOGIN_MAX_ATTEMPTS) {
            delay(FTP_LOGIN_RETRY_DELAY_MS);
        }
    }
    return false;
}

static bool hashBlock(const uint8_t *data, size_t size, void *context) {
    MD5Builder *md5 = static_cast<MD5Builder *>(context);
    otaError = esp_ota_write(otaHandle, data, size);
    if (otaError != ESP_OK) {
        return false;
    }
    otaWrittenBytes += size;
    md5->add(data, size);
    return true;
}

static void printReceiveDiagnostic(const FtpDownloadParser *parser, const char *reason,
    unsigned long elapsedMs, unsigned long idleMs, unsigned long firstRxMs,
    size_t wireBytes, size_t controlBytes, const uint8_t *trace, size_t traceBytes) {
    Serial.printf("[FTP DIAG] reason=%s, elapsed=%lu ms, idle=%lu ms.\n",
        reason, elapsedMs, idleMs);
    Serial.printf("[FTP DIAG] wire=%lu, payload=%lu, control=%lu, firstRX=%lu ms.\n",
        (unsigned long)wireBytes, (unsigned long)parser->received,
        (unsigned long)controlBytes, firstRxMs);
    Serial.printf("[FTP DIAG] remaining=%lu, reported=%lu, partial=%lu, complete=%u, failed=%u.\n",
        (unsigned long)parser->remaining, (unsigned long)parser->reported,
        (unsigned long)parser->lineLength, (unsigned int)parser->complete,
        (unsigned int)parser->failed);
    Serial.printf("[FTP DIAG] idleLimit=%lu ms, transferLimit=%lu ms, controlSaved=%lu/%lu.\n",
        RX_IDLE_TIMEOUT_MS, TRANSFER_TIMEOUT_MS, (unsigned long)traceBytes,
        (unsigned long)controlBytes);
    if (wireBytes == 0) {
        Serial.println("[FTP DIAG] No UART bytes received after this command.");
    }
    // Trace contains only control/header bytes, never declared binary payload bytes.
    for (size_t index = 0; index < traceBytes; ++index) {
        if (index % FTP_DIAG_HEX_ROW_BYTES == 0) {
            Serial.printf("[FTP CONTROL HEX] ");
        }
        Serial.printf("%02X ", (unsigned int)trace[index]);
        if ((index + 1) % FTP_DIAG_HEX_ROW_BYTES == 0 || index + 1 == traceBytes) {
            Serial.println();
        }
    }
}

static void reportWriteProgress(bool finalReport) {
    if (otaExpectedBytes == 0) {
        return;
    }
    unsigned int percent = (unsigned int)(otaWrittenBytes * 100UL / otaExpectedBytes);
    unsigned long now = millis();
    if ((finalReport && percent == progressPercent) ||
        (!finalReport && (percent <= progressPercent ||
        (unsigned long)(now - lastProgressMs) < PROGRESS_INTERVAL_MS))) {
        return;
    }
    char text[PROGRESS_LOG_BYTES];
    int length = snprintf(text, sizeof(text), "[FOTA] %u%%\n", percent);
    if (length <= 0 || (size_t)length >= sizeof(text) ||
        Serial.availableForWrite() < length || ModemAT_rawAvailable() != 0) {
        return;
    }
    Serial.write((const uint8_t *)text, (size_t)length);
    progressPercent = percent;
    lastProgressMs = now;
}

static bool settleMetadataError() {
    size_t length = 0;
    unsigned long start = millis();
    unsigned long lastRx = start;
    while ((unsigned long)(millis() - start) < QUERY_TIMEOUT_MS) {
        int byte = ModemAT_rawRead();
        if (byte < 0) {
            if (length == 0 && (unsigned long)(millis() - lastRx) >= RESPONSE_QUIET_MS) {
                responseReady = true;
                return true;
            }
            delay(1);
            continue;
        }
        lastRx = millis();
        if (byte == '\r' || byte == '\n') {
            if (length > 0) {
                controlLine[length] = '\0';
                if (strcmp(controlLine, "ERROR") && strncmp(controlLine, "+CME ERROR:", 11) &&
                    strncmp(controlLine, "+CMS ERROR:", 11)) {
                    return false;
                }
                length = 0;
            }
        } else {
            if (byte < 32 || byte > 126 || length + 1 >= sizeof(controlLine)) {
                return false;
            }
            controlLine[length++] = (char)byte;
        }
    }
    return false;
}

static bool downloadFile(const char *path, size_t maximumSize, size_t *receivedSize,
    MD5Builder *md5 = NULL) {
    *receivedSize = 0;
    dataDisconnectRecovery = false;
    bool dataDisconnected = false;
    if (!commandFits(snprintf(commandBuffer, sizeof(commandBuffer),
        "AT+FTPGET=%s,2,1", path))) {
        return false;
    }
    FtpDownloadParser parser;
    ftpParserBegin(&parser, receiveBuffer, sizeof(receiveBuffer), maximumSize,
        md5 == NULL ? NULL : hashBlock, md5);
    if (parser.failed || !sendRawCommand(commandBuffer, false)) {
        return false;
    }
    unsigned long start = millis();
    unsigned long lastRx = start;
    unsigned long firstRxMs = 0;
    size_t wireBytes = 0;
    size_t controlBytes = 0;
    size_t traceBytes = 0;
    uint8_t trace[FTP_DIAG_CONTROL_BYTES];
    const char *reason = "TRANSFER_TIMEOUT";
    while ((unsigned long)(millis() - start) < TRANSFER_TIMEOUT_MS) {
        int byte = ModemAT_rawRead();
        if (byte < 0) {
            unsigned long idleMs = (unsigned long)(millis() - lastRx);
            if (md5 != NULL && parser.lineLength == 0) {
                reportWriteProgress(parser.complete);
            }
            if (parser.complete && parser.remaining == 0 && parser.lineLength == 0 &&
                idleMs >= RESPONSE_QUIET_MS) {
                responseReady = true;
                *receivedSize = parser.received;
                Serial.printf("[FTP COMPLETE] Received %lu bytes; modem reported %lu.\n",
                    (unsigned long)parser.received, (unsigned long)parser.reported);
                return true;
            }
            if (idleMs >= RX_IDLE_TIMEOUT_MS) {
                reason = wireBytes == 0 ? "NO_RESPONSE_TIMEOUT" : "RX_IDLE_TIMEOUT";
                break;
            }
            delay(1);
            continue;
        }
        lastRx = millis();
        if (wireBytes == 0) {
            firstRxMs = (unsigned long)(lastRx - start);
        }
        ++wireBytes;
        if (parser.remaining == 0) {
            ++controlBytes;
            if (traceBytes < sizeof(trace)) {
                trace[traceBytes] = (uint8_t)byte;
                ++traceBytes;
            }
        }
        if (parser.remaining == 0 && (byte == '\r' || byte == '\n') &&
            !strcmp(parser.line, "+FTP: Server Data Link Disconnect")) {
            dataDisconnected = true;
        }
        ftpParserFeed(&parser, (uint8_t)byte);
        if (parser.failed) {
            reason = "PARSER_REJECTED";
            break;
        }
    }
    // A normal completion may include this notification; only an incomplete,
    // cleanly framed transfer followed by the idle timeout enables session recovery.
    if (dataDisconnected && !parser.failed && !parser.complete &&
        parser.remaining == 0 && parser.lineLength == 0 &&
        !strcmp(reason, "RX_IDLE_TIMEOUT")) {
        dataDisconnectRecovery = true;
        Serial.println("[FTP RECOVERY] Data link disconnected without transfer completion.");
    }
    unsigned long finished = millis();
    printReceiveDiagnostic(&parser, reason, (unsigned long)(finished - start),
        (unsigned long)(finished - lastRx), firstRxMs, wireBytes, controlBytes,
        trace, traceBytes);
    Serial.printf("[ERROR] FTP receive failed: bytes=%lu, remaining=%lu, complete=%u.\n",
        (unsigned long)parser.received, (unsigned long)parser.remaining,
        (unsigned int)parser.complete);
    if (parser.lineLength > 0) {
        Serial.printf("[FTP CONTROL/PARTIAL] %s\n", parser.line);
    }
    if (md5 == NULL && parser.failed &&
        (!strcmp(parser.line, "ERROR") || !strncmp(parser.line, "+CME ERROR:", 11) ||
        !strncmp(parser.line, "+CMS ERROR:", 11)) && settleMetadataError()) {
        Serial.println("[STATE] Complete metadata error boundary; bounded retry allowed.");
    } else {
        Serial.println("[INFO] No retry or cleanup at an unresolved response boundary.");
    }
    return false;
}

static bool readExpectedMd5Once(char *expected) {
    size_t size = 0;
    if (!downloadFile(MD5_PATH, MD5_TEXT_MAX_BYTES, &size)) {
        Serial.println("[ERROR] MD5 file download failed; content was not validated.");
        return false;
    }
    if (size < 32 || size > MD5_TEXT_MAX_BYTES) {
        Serial.println("[ERROR] MD5 file must contain 32 hexadecimal digits and optional CR/LF.");
        return false;
    }
    for (size_t index = 0; index < 32; ++index) {
        if (!isxdigit(receiveBuffer[index])) {
            return false;
        }
        expected[index] = (char)tolower(receiveBuffer[index]);
    }
    expected[32] = '\0';
    for (size_t index = 32; index < size; ++index) {
        if (receiveBuffer[index] != '\r' && receiveBuffer[index] != '\n') {
            return false;
        }
    }
    return true;
}

static bool readExpectedSizeOnce(size_t *expectedSize) {
    size_t size = 0;
    if (!downloadFile(SIZE_PATH, SIZE_TEXT_MAX_BYTES, &size) || size == 0) {
        Serial.println("[FAIL] Firmware size file download failed or empty.");
        return false;
    }
    size_t value = 0;
    size_t index = 0;
    while (index < size && receiveBuffer[index] >= '0' && receiveBuffer[index] <= '9') {
        unsigned int digit = receiveBuffer[index] - '0';
        if (value > (MAX_FIRMWARE_BYTES - digit) / 10) {
            return false;
        }
        value = value * 10 + digit;
        ++index;
    }
    if (index == 0 || value == 0) {
        return false;
    }
    while (index < size) {
        if (receiveBuffer[index] != '\r' && receiveBuffer[index] != '\n') {
            return false;
        }
        ++index;
    }
    *expectedSize = value;
    Serial.printf("[EXPECTED SIZE] %lu bytes.\n", (unsigned long)value);
    return true;
}

static bool readExpectedMd5(char *expected) {
    for (unsigned int attempt = 1; attempt <= METADATA_MAX_ATTEMPTS; ++attempt) {
        Serial.printf("[MD5 FILE] Attempt %u/%u.\n", attempt, METADATA_MAX_ATTEMPTS);
        if (readExpectedMd5Once(expected)) {
            return true;
        }
        if (!responseReady) {
            return false;
        }
        if (attempt < METADATA_MAX_ATTEMPTS) {
            delay(METADATA_RETRY_DELAY_MS);
        }
    }
    return false;
}

static bool readExpectedSize(size_t *expectedSize) {
    for (unsigned int attempt = 1; attempt <= METADATA_MAX_ATTEMPTS; ++attempt) {
        Serial.printf("[SIZE FILE] Attempt %u/%u.\n", attempt, METADATA_MAX_ATTEMPTS);
        if (readExpectedSizeOnce(expectedSize)) {
            return true;
        }
        if (!responseReady) {
            return false;
        }
        if (attempt < METADATA_MAX_ATTEMPTS) {
            delay(METADATA_RETRY_DELAY_MS);
        }
    }
    return false;
}

static bool verifyFirmware() {
    char expected[33];
    size_t firmwareSize = 0;
    size_t expectedSize = 0;
    if (!readExpectedSize(&expectedSize) || !readExpectedMd5(expected)) {
        return false;
    }
    Serial.printf("[EXPECTED MD5] %s\n", expected);
    Serial.printf("[INFO] Streaming firmware with a %lu-byte MD5 buffer.\n",
        (unsigned long)READ_CHUNK_BYTES);
    otaPartition = esp_ota_get_next_update_partition(NULL);
    if (otaPartition == NULL || expectedSize > otaPartition->size) {
        Serial.println("[OTA FAIL] No suitable inactive OTA partition for this image.");
        return false;
    }
    Serial.printf("[OTA] Pre-erasing %lu bytes in partition %s before FTPGET.\n",
        (unsigned long)expectedSize, otaPartition->label);
    // A known size erases the image area now; sequential writes do not erase on demand.
    otaError = esp_ota_begin(otaPartition, expectedSize, &otaHandle);
    if (otaError != ESP_OK) {
        Serial.printf("[OTA FAIL] Begin/pre-erase failed: %s.\n", esp_err_to_name(otaError));
        return false;
    }
    otaStarted = true;
    otaWrittenBytes = 0;
    otaExpectedBytes = expectedSize;
    progressPercent = 0;
    lastProgressMs = millis();
    Serial.println("[FOTA] 0%");
    Serial.println("[OTA] Pre-erase complete; starting write-only firmware stream.");
    MD5Builder md5;
    md5.begin();
    if (!downloadFile(FIRMWARE_PATH, expectedSize, &firmwareSize, &md5)) {
        return false;
    }
    if (firmwareSize != expectedSize) {
        Serial.println("[FAIL] Firmware size does not match the size file.");
        return false;
    }
    md5.calculate();
    char actual[33];
    md5.getChars(actual);
    Serial.printf("[RECEIVED MD5] %s\n", actual);
    if (strcmp(actual, expected)) {
        Serial.println("[FAIL] Firmware MD5 mismatch; inactive OTA image will be aborted.");
        return false;
    }
    Serial.println("[PASS] Firmware byte count and MD5 verified using a 1024-byte RAM buffer.");
    Serial.println("[OTA] Inactive slot written; activation deferred until cleanup succeeds.");
    return true;
}

static bool verifyWithSessionRecovery() {
    for (unsigned int attempt = 1; attempt <= FTP_SESSION_MAX_ATTEMPTS; ++attempt) {
        Serial.printf("[FTP SESSION] Attempt %u/%u.\n", attempt, FTP_SESSION_MAX_ATTEMPTS);
        dataDisconnectRecovery = false;
        if (!loginFtp()) {
            return false;
        }
        if (verifyFirmware()) {
            return true;
        }
        if (otaStarted) {
            esp_ota_abort(otaHandle);
            otaStarted = false;
            Serial.println("[OTA] Partial inactive image aborted before session recovery.");
        }
        if (!dataDisconnectRecovery || attempt == FTP_SESSION_MAX_ATTEMPTS) {
            return false;
        }
        // Explicit recovery exception: the disconnect line and following idle period
        // permit only session teardown/relogin, not continuation of the old download.
        responseReady = true;
        controlLength = 0;
        Serial.println("[FTP RECOVERY] Restarting from FTPLOGOUT/FTPLOGIN and size metadata.");
        delay(FTP_SESSION_RETRY_DELAY_MS);
    }
    return false;
}

static bool restoreEcho() {
    if (!responseReady) {
        Serial.println("[INFO] Echo restore skipped; response boundary is unresolved.");
        return false;
    }
    char value[VALUE_BUFFER_BYTES];
    if (!rawControl("ATE1", NULL, value, sizeof(value))) {
        Serial.println("[FAIL] Modem echo restore was not confirmed.");
        return false;
    }
    Serial.println("[STATE] Modem echo restored (ATE1).");
    return true;
}

static bool powerOffModemBeforeRestart() {
    if (!responseReady || ModemAT_rawAvailable() != 0) {
        Serial.println("[FAIL] Pending modem response; GPIO shutdown not started.");
        return false;
    }
    // Restore the shared AT parser only after the raw transaction boundary is known.
    ModemAT_begin(MDMSerial, Serial, QUIET_MS);
    rawStarted = false;
    ModemPowerOffResult result = ModemPower_powerOff();
    if (result != MODEM_POWER_OFF_AT_SILENT) {
        Serial.println("[FAIL] GPIO shutdown not confirmed by AT silence; MCU restart blocked.");
        return false;
    }
    responseReady = false;
    Serial.println("[STATE] GPIO shutdown reached AT silence; physical OFF is not measured.");
    return true;
}

static bool closeSession() {
    if (!responseReady) {
        return false;
    }
    char value[VALUE_BUFFER_BYTES];
    if (ftpLoggedIn) {
        if (!rawControl("AT+FTPLOGOUT", "+FTPLOGOUT:", value, sizeof(value)) ||
            strcmp(value, "User logged out")) {
            return false;
        }
        ftpLoggedIn = false;
    }
    if (!rawControl("AT+XIIC=0", NULL, value, sizeof(value)) ||
        !rawControl("AT+XIIC?", "+XIIC:", value, sizeof(value))) {
        return false;
    }
    unsigned int state = 0;
    char ip[48];
    char extra = 0;
    if (sscanf(value, " %u,%47s %c", &state, ip, &extra) != 2 ||
        state != 0 || strcmp(ip, "0.0.0.0")) {
        return false;
    }
    Serial.println("[STATE] FTP logged out and data link released.");
    return true;
}

void setup() {
    Serial.begin(PC_BAUD);
    unsigned long start = millis();
    while (!Serial && (unsigned long)(millis() - start) < SERIAL_WAIT_MS) {
        delay(1);
    }
    Serial.println("[INFO] FOTAUpdate / ESP32-S3 / one run per reset.");
    Serial.println("[WARNING] SIM data is consumed. Bounded login, metadata and disconnect recovery attempts.");
    Serial.println("[WARNING] Writes inactive OTA slot. Success shuts down modem by GPIO and reboots MCU; no PSRAM.");
    if (!settingsValid()) {
        return;
    }
    if (MDMSerial.setRxBufferSize(UART_RX_BUFFER_BYTES) < UART_RX_BUFFER_BYTES) {
        Serial.println("[ERROR] UART RX buffer allocation failed.");
        return;
    }
    bool powerReady = ModemPower_begin(&POWER_CONFIG);
    MDMSerial.begin(MODEM_BAUD, SERIAL_8N1, MODEM_RX_PIN, MODEM_TX_PIN);
    ModemAT_begin(MDMSerial, Serial, QUIET_MS);
    if (!powerReady || !ModemPower_powerOn() || !prepareNetwork() ||
        !execute("ATE0", QUERY_TIMEOUT_MS) || !ModemAT_enterRawMode()) {
        Serial.println("[FAIL] Initialization failed; inspect modem state. No retry.");
        return;
    }
    rawStarted = true;
    Serial.println("[STATE] Modem echo disabled (ATE0); starting FTP commands.");
    bool verified = verifyWithSessionRecovery();
    if (!verified && otaStarted) {
        Serial.printf("[OTA FAIL] Aborting inactive image; update error=%u.\n",
            (unsigned int)otaError);
        esp_ota_abort(otaHandle);
        otaStarted = false;
    }
    bool released = closeSession();
    bool echoRestored = restoreEcho();
    if (!verified || !released || !echoRestored) {
        if (otaStarted) {
            esp_ota_abort(otaHandle);
            otaStarted = false;
        }
        Serial.println("[DONE] OTA not activated; current firmware retained. No retry.");
        return;
    }
    if (!powerOffModemBeforeRestart()) {
        esp_ota_abort(otaHandle);
        otaStarted = false;
        Serial.println("[DONE] OTA not activated; modem shutdown requires inspection.");
        return;
    }
    // esp_ota_end consumes the handle even when image validation fails.
    otaError = esp_ota_end(otaHandle);
    otaStarted = false;
    if (otaError != ESP_OK) {
        Serial.printf("[OTA FAIL] Final image validation failed: %s.\n",
            esp_err_to_name(otaError));
        return;
    }
    otaError = esp_ota_set_boot_partition(otaPartition);
    if (otaError != ESP_OK) {
        Serial.printf("[OTA FAIL] Boot selection failed: %s.\n", esp_err_to_name(otaError));
        return;
    }
    Serial.println("[OTA PASS] Image validated and selected for next boot. Restarting MCU.");
    Serial.flush();
    delay(MCU_RESTART_DELAY_MS);
    ESP.restart();
}

void loop() {
    // Consume late bytes only. Never start another download or print binary payloads.
    if (rawStarted) {
        while (ModemAT_rawRead() >= 0) {
        }
    } else if (ModemAT_isInitialized()) {
        ModemAT_pollIdle();
    }
    delay(1);
}
