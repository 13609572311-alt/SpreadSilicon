// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "support.h"
#include <ctype.h>
#include <inttypes.h>
#include <limits.h>
#include <libxml/parser.h>
#include <libxml/tree.h>
#include <stdlib.h>
#include <string.h>

static const char alphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

Json *binary_json(const void *data, size_t size)
{
    if (size > (SIZE_MAX - 1) / 4 * 3) fail("base64 extent overflow");
    const uint8_t *bytes = data;
    char *encoded = allocate((size + 2) / 3 * 4 + 1);
    for (size_t index = 0, out = 0; index < size; index += 3, out += 4) {
        uint32_t value = (uint32_t)bytes[index] << 16;
        if (size - index > 1) value |= (uint32_t)bytes[index + 1] << 8;
        if (size - index > 2) value |= bytes[index + 2];
        encoded[out] = alphabet[value >> 18];
        encoded[out + 1] = alphabet[(value >> 12) & 63];
        encoded[out + 2] = size - index > 1 ? alphabet[(value >> 6) & 63] : '=';
        encoded[out + 3] = size - index > 2 ? alphabet[value & 63] : '=';
    }
    Json *result = json_object();
    put(result, "$binary", json_string(encoded));
    free(encoded);
    return result;
}

Buffer binary(Json *value)
{
    const char *encoded = text(required(value, "$binary"));
    Buffer result = {0};
    uint32_t group = 0;
    unsigned used = 0, padding = 0;
    bool ended = false;
    for (const unsigned char *cursor = (const unsigned char *)encoded; *cursor; cursor++) {
        if (isspace(*cursor)) continue;
        if (ended) fail("base64 data after padding");
        const char *digit = strchr(alphabet, *cursor);
        if (*cursor == '=') padding++;
        else if (!digit || padding) fail("invalid base64 data");
        group = (group << 6) | (digit ? (uint32_t)(digit - alphabet) : 0);
        if (++used != 4) continue;
        if (padding > 2 || (padding && (group & ((UINT32_C(1) << (padding * 8)) - 1))))
            fail("invalid base64 padding");
        uint8_t decoded[] = {(uint8_t)(group >> 16), (uint8_t)(group >> 8), (uint8_t)group};
        buffer_append(&result, decoded, 3 - padding);
        ended = padding != 0;
        used = 0;
        group = 0;
    }
    if (used) fail("truncated base64 data");
    return result;
}

static xmlNode *element_next(xmlNode *node)
{
    while (node && node->type != XML_ELEMENT_NODE) node = node->next;
    return node;
}

static Json *read_node(xmlNode *node, Json *references)
{
    xmlChar *reference = xmlGetProp(node, BAD_CAST "IDREF");
    if (reference) {
        Json *value = get(references, (const char *)reference);
        if (!value) fail("unresolved plist object reference: %s", reference);
        xmlFree(reference);
        return json_copy(value);
    }
    const char *tag = (const char *)node->name;
    Json *result;
    if (!strcmp(tag, "dict")) {
        result = json_object();
        for (xmlNode *child = element_next(node->children); child;) {
            if (strcmp((const char *)child->name, "key")) fail("plist dictionary lacks a key");
            Json *key = read_node(child, references);
            child = element_next(child->next);
            if (!child) fail("odd plist dictionary");
            if (get(result, text(key))) fail("duplicate plist dictionary key: %s", text(key));
            if (!strcmp(text(key), "$binary")) fail("reserved plist JSON encoding key");
            put(result, text(key), read_node(child, references));
            child = element_next(child->next);
        }
    } else if (!strcmp(tag, "array")) {
        result = json_array();
        for (xmlNode *child = element_next(node->children); child; child = element_next(child->next))
            push(result, read_node(child, references));
    } else if (!strcmp(tag, "true") || !strcmp(tag, "false")) {
        result = json_bool(!strcmp(tag, "true"));
    } else {
        xmlChar *content = xmlNodeGetContent(node);
        const char *value = content ? (const char *)content : "";
        if (!strcmp(tag, "integer")) while (isspace((unsigned char)*value)) value++;
        if (!strcmp(tag, "string") || !strcmp(tag, "key")) result = json_string(value);
        else if (!strcmp(tag, "integer")) result = *value == '-' ? json_int(parse_i64(value)) : json_uint(parse_u64(*value ? value : "0"));
        else if (!strcmp(tag, "data")) {
            result = json_object();
            put(result, "$binary", json_string(value));
            Buffer decoded = binary(result);
            result = binary_json(decoded.data, decoded.size);
            buffer_free(&decoded);
        } else fail("unsupported plist element: %s", tag);
        xmlFree(content);
    }
    xmlChar *identifier = xmlGetProp(node, BAD_CAST "ID");
    if (identifier) {
        if (get(references, (const char *)identifier)) fail("duplicate plist object ID: %s", identifier);
        put(references, (const char *)identifier, json_copy(result));
        xmlFree(identifier);
    }
    return result;
}

Json *plist_read(const void *data, size_t size)
{
    const void *terminator = memchr(data, 0, size);
    if (terminator) size = (size_t)((const uint8_t *)terminator - (const uint8_t *)data);
    if (size > INT_MAX) fail("plist XML is too large");
    xmlDoc *document = xmlReadMemory(data, (int)size, NULL, NULL, XML_PARSE_NONET);
    if (!document) fail("invalid plist XML");
    xmlNode *root = xmlDocGetRootElement(document);
    if (root && !strcmp((const char *)root->name, "plist")) root = element_next(root->children);
    if (!root) fail("empty plist XML");
    Json *result = read_node(root, json_object());
    xmlFreeDoc(document);
    return result;
}

static xmlNode *write_node(Json *value)
{
    xmlNode *node;
    if (yyjson_mut_is_obj(value)) {
        Json *data = get(value, "$binary");
        if (data && count(value) == 1) {
            node = xmlNewNode(NULL, BAD_CAST "data");
            if (!node) fail("plist XML allocation failed");
            xmlAddChild(node, xmlNewText(BAD_CAST text(data)));
            return node;
        }
        node = xmlNewNode(NULL, BAD_CAST "dict");
        yyjson_mut_obj_iter iterator;
        yyjson_mut_obj_iter_init(value, &iterator);
        Json *key;
        while ((key = yyjson_mut_obj_iter_next(&iterator))) {
            xmlNode *key_node = xmlNewChild(node, NULL, BAD_CAST "key", NULL);
            xmlAddChild(key_node, xmlNewText(BAD_CAST text(key)));
            xmlAddChild(node, write_node(yyjson_mut_obj_iter_get_val(key)));
        }
    } else if (yyjson_mut_is_arr(value)) {
        node = xmlNewNode(NULL, BAD_CAST "array");
        for (size_t index = 0; index < count(value); index++) xmlAddChild(node, write_node(item(value, index)));
    } else if (yyjson_mut_is_bool(value)) {
        node = xmlNewNode(NULL, BAD_CAST (truth(value) ? "true" : "false"));
    } else if (yyjson_mut_is_int(value)) {
        node = xmlNewNode(NULL, BAD_CAST "integer");
        xmlNewProp(node, BAD_CAST "size", BAD_CAST "64");
        char *encoded = stringf("0x%" PRIx64, number(value));
        xmlNodeSetContent(node, BAD_CAST encoded);
        free(encoded);
    } else if (yyjson_mut_is_str(value)) {
        node = xmlNewNode(NULL, BAD_CAST "string");
        xmlAddChild(node, xmlNewText(BAD_CAST text(value)));
    } else fail("unsupported plist JSON value");
    if (!node) fail("plist XML allocation failed");
    return node;
}

Buffer plist_write(Json *value)
{
    xmlNode *node = write_node(value);
    xmlBuffer *encoded = xmlBufferCreate();
    if (!encoded || xmlNodeDump(encoded, NULL, node, 0, 0) < 0) fail("plist XML serialization failed");
    Buffer result = {0};
    buffer_append(&result, xmlBufferContent(encoded), xmlBufferLength(encoded));
    buffer_append(&result, "", 1);
    xmlBufferFree(encoded);
    xmlFreeNode(node);
    return result;
}
