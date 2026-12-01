#ifndef FTP_DOWNLOAD_PARSER_H
#define FTP_DOWNLOAD_PARSER_H

#include <ctype.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

// The sink must return promptly and must not log or issue UART commands.
typedef bool (*FtpDataSink)(const uint8_t *data, size_t size, void *context);

// Parse exact-length binary frames independently of modem frame and RAM block sizes.
struct FtpDownloadParser {
    uint8_t *data;
    size_t capacity;
    size_t received;
    size_t remaining;
    size_t lineLength;
    size_t reported;
    size_t buffered;
    size_t maxBytes;
    FtpDataSink sink;
    void *context;
    char line[192];
    bool complete;
    bool failed;
};

static bool ftpParseSize(const char *text, size_t *value) {
    if (text == NULL || value == NULL) {
        return false;
    }
    while (*text == ' ' || *text == '\t') {
        ++text;
    }
    if (!isdigit((unsigned char)*text)) {
        return false;
    }
    size_t result = 0;
    while (isdigit((unsigned char)*text)) {
        size_t digit = (size_t)(*text - '0');
        if (result > (SIZE_MAX - digit) / 10) {
            return false;
        }
        result = result * 10 + digit;
        ++text;
    }
    while (*text == ' ' || *text == '\t') {
        ++text;
    }
    if (*text != '\0') {
        return false;
    }
    *value = result;
    return true;
}

static void ftpParserBegin(FtpDownloadParser *parser, uint8_t *data, size_t capacity,
    size_t maxBytes = 0, FtpDataSink sink = NULL, void *context = NULL) {
    memset(parser, 0, sizeof(*parser));
    parser->data = data;
    parser->capacity = capacity;
    parser->maxBytes = maxBytes == 0 ? capacity : maxBytes;
    parser->sink = sink;
    parser->context = context;
    if (data == NULL || capacity == 0 || (sink == NULL && parser->maxBytes > capacity)) {
        parser->failed = true;
    }
}

static void ftpParserLine(FtpDownloadParser *parser) {
    static const char PREFIX[] = "+FTPGET:";
    static const char COMPLETE[] = "OK.total length is ";
    const char *line = parser->line;
    if (!strcmp(line, "ERROR") || !strncmp(line, "+CME ERROR:", 11) ||
        !strncmp(line, "+CMS ERROR:", 11) || !strcmp(line, "+PBREADY")) {
        parser->failed = true;
        return;
    }
    if (strncmp(line, PREFIX, sizeof(PREFIX) - 1) != 0) {
        // A per-transfer data disconnect is not an FTP control-session logout.
        if (*line && strcmp(line, "OK") &&
            strcmp(line, "+FTP: Server Data Link Disconnect")) {
            parser->failed = true;
        }
        return;
    }
    line += sizeof(PREFIX) - 1;
    while (*line == ' ') {
        ++line;
    }
    if (parser->complete || strncmp(line, COMPLETE, sizeof(COMPLETE) - 1) != 0 ||
        !ftpParseSize(line + sizeof(COMPLETE) - 1, &parser->reported) ||
        parser->reported != parser->received) {
        parser->failed = true;
        return;
    }
    if (parser->sink != NULL && parser->buffered > 0) {
        if (!parser->sink(parser->data, parser->buffered, parser->context)) {
            parser->failed = true;
            return;
        }
        parser->buffered = 0;
    }
    parser->complete = true;
}

static void ftpParserFeed(FtpDownloadParser *parser, uint8_t value) {
    if (parser->failed) {
        return;
    }
    if (parser->remaining > 0) {
        parser->data[parser->buffered] = value;
        ++parser->buffered;
        ++parser->received;
        --parser->remaining;
        if (parser->sink != NULL && parser->buffered == parser->capacity) {
            if (!parser->sink(parser->data, parser->buffered, parser->context)) {
                parser->failed = true;
                return;
            }
            parser->buffered = 0;
        }
        return;
    }
    // Only a comma after a numeric FTPGET header switches to binary mode.
    if (value == ',' && parser->lineLength >= 9 &&
        strncmp(parser->line, "+FTPGET:", 8) == 0) {
        parser->line[parser->lineLength] = '\0';
        size_t frameSize = 0;
        if (parser->complete || !ftpParseSize(parser->line + 8, &frameSize) ||
            frameSize > parser->maxBytes - parser->received) {
            parser->failed = true;
            return;
        }
        parser->remaining = frameSize;
        parser->lineLength = 0;
        parser->line[0] = '\0';
        return;
    }
    if (value == '\r' || value == '\n') {
        if (parser->lineLength > 0) {
            parser->line[parser->lineLength] = '\0';
            ftpParserLine(parser);
            if (parser->failed) {
                return;
            }
            parser->lineLength = 0;
            parser->line[0] = '\0';
        }
        return;
    }
    if (value < 32 || value > 126 || parser->lineLength + 1 >= sizeof(parser->line)) {
        parser->failed = true;
        return;
    }
    parser->line[parser->lineLength] = (char)value;
    ++parser->lineLength;
    parser->line[parser->lineLength] = '\0';
}

#endif
