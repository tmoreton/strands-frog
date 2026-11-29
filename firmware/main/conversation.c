#include "conversation.h"

#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "cJSON.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "pet_memory.h"

typedef struct {
    char user[CONVERSATION_USER_BYTES + 1];
    char assistant[CONVERSATION_ASSISTANT_BYTES + 1];
} conversation_pair_t;

// Access belongs to the voice worker, or the idle owner entering deep sleep.
static conversation_pair_t *pairs;
static unsigned pair_count;
static int64_t last_turn;

// Match Unicode whitespace accepted by the backend's nonblank message check.
// The caller has already validated UTF-8 before decoding these codepoints.
static bool has_text(const char *text)
{
    const unsigned char *cursor = (const unsigned char *)text;
    while (*cursor) {
        uint32_t codepoint = *cursor++;
        unsigned continuation = 0;
        if (codepoint >= 0xf0) {
            continuation = 3;
            codepoint &= 0x07;
        } else if (codepoint >= 0xe0) {
            continuation = 2;
            codepoint &= 0x0f;
        } else if (codepoint >= 0xc0) {
            continuation = 1;
            codepoint &= 0x1f;
        }
        for (unsigned i = 0; i < continuation; ++i) {
            codepoint = (codepoint << 6) | (*cursor++ & 0x3f);
        }
        bool whitespace = codepoint == ' ' || codepoint == '\n' || codepoint == 0x85 ||
            codepoint == 0xa0 || codepoint == 0x1680 ||
            (codepoint >= 0x2000 && codepoint <= 0x200a) || codepoint == 0x2028 ||
            codepoint == 0x2029 || codepoint == 0x202f || codepoint == 0x205f || codepoint == 0x3000;
        if (!whitespace) {
            return true;
        }
    }
    return false;
}

static bool copy_message(char *destination, size_t capacity, const char *source)
{
    if (source == NULL) {
        return false;
    }
    size_t length = strnlen(source, capacity);
    if (length == capacity) {
        length = capacity - 1;
        // A continuation at the boundary belongs to a partly excluded codepoint.
        while (length > 0 && ((unsigned char)source[length] & 0xc0) == 0x80) {
            --length;
        }
    }
    memcpy(destination, source, length);
    destination[length] = '\0';
    return pet_memory_is_valid(destination) && has_text(destination);
}

void conversation_reset(void)
{
    free(pairs);
    pairs = NULL;
    pair_count = 0;
    last_turn = 0;
}

static void discard_oldest(unsigned count)
{
    pair_count -= count;
    memmove(pairs, pairs + count, pair_count * sizeof(*pairs));
    memset(pairs + pair_count, 0, count * sizeof(*pairs));
}

esp_err_t conversation_append(const char *user, const char *assistant)
{
    conversation_pair_t next = {0};
    if (!copy_message(next.user, sizeof(next.user), user) ||
        !copy_message(next.assistant, sizeof(next.assistant), assistant)) {
        return ESP_ERR_INVALID_ARG;
    }
    if (pairs == NULL) {
        pairs = heap_caps_calloc(CONVERSATION_MAX_PAIRS, sizeof(*pairs),
                                 MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (pairs == NULL) {
            return ESP_ERR_NO_MEM;
        }
    }
    if (pair_count == CONVERSATION_MAX_PAIRS) {
        discard_oldest(1);
    }
    pairs[pair_count++] = next;
    last_turn = esp_timer_get_time();
    return ESP_OK;
}

char *conversation_prepare(void)
{
    if (pair_count > 0 && esp_timer_get_time() - last_turn >= CONVERSATION_IDLE_US) {
        conversation_reset();
    }
    cJSON *array = cJSON_CreateArray();
    if (array == NULL) {
        return NULL;
    }
    for (unsigned i = 0; i < pair_count; ++i) {
        cJSON *pair = cJSON_CreateObject();
        if (pair == NULL) {
            goto failed;
        }
        if (!cJSON_AddItemToArray(array, pair)) {
            cJSON_Delete(pair);
            goto failed;
        }
        if (!cJSON_AddStringToObject(pair, "user", pairs[i].user) ||
            !cJSON_AddStringToObject(pair, "assistant", pairs[i].assistant)) {
            goto failed;
        }
    }
    unsigned dropped = 0;
    char *json = cJSON_PrintUnformatted(array);
    if (json == NULL) {
        goto failed;
    }
    while (strlen(json) > CONVERSATION_WIRE_BYTES) {
        cJSON_free(json);
        cJSON_DeleteItemFromArray(array, 0);
        ++dropped;
        json = cJSON_PrintUnformatted(array);
        if (json == NULL) {
            goto failed;
        }
    }
    cJSON_Delete(array);
    if (dropped > 0) {
        discard_oldest(dropped);
    }
    return json;

failed:
    cJSON_Delete(array);
    return NULL;
}
