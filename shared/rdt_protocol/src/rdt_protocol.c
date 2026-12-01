/**
 * @file
 * @brief Shared implementation of the Rover Data Transport protocol.
 */

#include <stddef.h>
#include <math.h>
#include "rdt_protocol.h"

/* ------------------ Static Helper Functions ------------------ */

/**
 * @brief Check that a message type uses its defined payload length.
 */
static bool RDT_Frame_ValidateLayout(uint8_t type, uint8_t length) {
    switch (type) {
        case RDT_CONTROL_TYPE:
            return length == RDT_CONTROL_LENGTH;

        case RDT_STATUS_TYPE:
            return length == RDT_STATUS_LENGTH;

        case RDT_HANDSHAKE_TYPE:
            return length == RDT_HANDSHAKE_LENGTH;

        default:
            return false;
    }
}

/**
 * @brief Reset a parser to its initial wait-for-start state.
 */
static void RDT_Parser_Reset(RDT_Parser_t *parser) {
    parser->state = RDT_PARSER_WAIT_START;
    parser->escaped = false;
    parser->body_length = 0U;
}

/**
 * @brief Consume one unescaped byte according to the parser state.
 */
static RDT_Result_t RDT_Parser_ConsumeByte(
    RDT_Parser_t *parser,
    uint8_t byte,
    RDT_Frame_t *frame
) {
    switch (parser->state) {
        case RDT_PARSER_READ_TYPE:
            parser->body[0] = byte;
            parser->body_length = 1U;
            parser->state = RDT_PARSER_READ_LENGTH;
            return RDT_RESULT_IN_PROGRESS;

        case RDT_PARSER_READ_LENGTH:
            parser->body[1] = byte;
            parser->body_length = 2U;
            parser->state = byte == 0U
                                ? RDT_PARSER_READ_CRC
                                : RDT_PARSER_READ_PAYLOAD;
            return RDT_RESULT_IN_PROGRESS;

        case RDT_PARSER_READ_PAYLOAD:
            parser->body[parser->body_length++] = byte;

            if (parser->body_length >=
                (uint16_t)parser->body[1] + 2U) {
                parser->state = RDT_PARSER_READ_CRC;
            }

            return RDT_RESULT_IN_PROGRESS;

        case RDT_PARSER_READ_CRC: {
            const uint8_t payload_length = parser->body[1];
            const uint16_t crc_data_length =
                (uint16_t)payload_length + 2U;

            if (!RDT_CRC8_Validate(
                    parser->body,
                    crc_data_length,
                    byte)) {
                RDT_Parser_Reset(parser);
                return RDT_RESULT_CRC_ERROR;
            }

            if (!RDT_Frame_ValidateLayout(
                    parser->body[0],
                    payload_length)) {
                RDT_Parser_Reset(parser);
                return RDT_RESULT_INVALID_FRAME;
            }

            frame->type = parser->body[0];
            frame->length = payload_length;
            frame->crc = byte;

            for (uint8_t i = 0U; i < payload_length; ++i) {
                frame->payload[i] = parser->body[i + 2U];
            }

            RDT_Parser_Reset(parser);
            return RDT_RESULT_FRAME_READY;
        }

        case RDT_PARSER_WAIT_START:
        default:
            return RDT_RESULT_INVALID_FRAME;
    }
}

/**
 * @brief Append one byte to an encoded frame, escaping reserved values.
 */
static bool RDT_AppendByte(
    uint8_t value,
    uint8_t *output,
    uint16_t capacity,
    uint16_t *position
) {
    const bool must_escape =
        value == RDT_START_BYTE || value == RDT_ESCAPE_BYTE;

    const uint16_t required = must_escape ? 2U : 1U;

    if (*position > capacity || capacity - *position < required) {
        return false;
    }

    if (must_escape) {
        output[(*position)++] = RDT_ESCAPE_BYTE;
    }

    output[(*position)++] = value;
    return true;
}

static bool RDT_ParseBatteryPercent(
    const uint8_t *text,
    uint8_t *battery_percent
) {
    if (text[0] < '0' || text[0] > '9' ||
        text[1] < '0' || text[1] > '9' ||
        text[2] < '0' || text[2] > '9') {
        return false;
    }

    const uint16_t value =
        (uint16_t)(text[0] - '0') * 100U +
        (uint16_t)(text[1] - '0') * 10U +
        (uint16_t)(text[2] - '0');

    if (value > 100U) {
        return false;
    }

    *battery_percent = (uint8_t)value;
    return true;
}

static bool RDT_ParseCurrent(const uint8_t *text, float *current_a) {
    if ((text[0] != '+' && text[0] != '-') ||
        text[1] < '0' || text[1] > '9' ||
        text[2] < '0' || text[2] > '9' ||
        text[3] != '.' ||
        text[4] < '0' || text[4] > '9' ||
        text[5] < '0' || text[5] > '9') {
        return false;
    }

    const int32_t scaled =
        (int32_t)(text[1] - '0') * 1000 +
        (int32_t)(text[2] - '0') * 100 +
        (int32_t)(text[4] - '0') * 10 +
        (int32_t)(text[5] - '0');

    *current_a = (float)scaled / 100.0f;
    if (text[0] == '-') {
        *current_a = -*current_a;
    }

    return true;
}

static bool RDT_ParseSpeed(const uint8_t *text, int32_t *speed_mm_s) {
    if ((text[0] != '+' && text[0] != '-') ||
        text[1] < '0' || text[1] > '9' ||
        text[2] < '0' || text[2] > '9' ||
        text[3] < '0' || text[3] > '9') {
        return false;
    }

    int32_t value =
        (int32_t)(text[1] - '0') * 100 +
        (int32_t)(text[2] - '0') * 10 +
        (int32_t)(text[3] - '0');

    if (text[0] == '-') {
        value = -value;
    }

    *speed_mm_s = value;
    return true;
}

/* ------------------------------------------------------------- */


/* ------------------ Public Protocol Functions ------------------ */

uint8_t RDT_CRC8_Calculate(const uint8_t *data, uint16_t length) {
    uint8_t crc = 0x00U;

    for (uint16_t byte = 0; byte < length; ++byte) {
        crc ^= data[byte];

        for (uint8_t bit = 0; bit < 8U; ++bit) {
            if (crc & 0x80U) {
                crc = (uint8_t) ((crc << 1U) ^ RDT_CRC8_POLYNOMIAL);
            } else {
                crc = (uint8_t) (crc << 1U);
            }
        }
    }

    return crc;
}

bool RDT_CRC8_Validate(
    const uint8_t *data,
    uint16_t length,
    uint8_t expected_crc
) {
    uint8_t calculated_crc = RDT_CRC8_Calculate(data, length);

    return calculated_crc == expected_crc;
}

RDT_Result_t RDT_Frame_Encode(
    RDT_Frame_t *frame,
    uint8_t *output,
    uint16_t output_capacity,
    uint16_t *output_length
) {
    if (frame == NULL || output == NULL || output_length == NULL) {
        return RDT_RESULT_INVALID_FRAME;
    }

    if (!RDT_Frame_ValidateLayout(frame->type, frame->length)) {
        return RDT_RESULT_INVALID_FRAME;
    }

    if (output_capacity == 0U) {
        return RDT_RESULT_BUFFER_TOO_SMALL;
    }

    const uint16_t crc_data_length = (uint16_t)frame->length + 2U;

    uint8_t crc_data[257];
    crc_data[0] = frame->type;
    crc_data[1] = frame->length;

    for (uint8_t i = 0; i < frame->length; ++i) {
        crc_data[i + 2U] = frame->payload[i];
    }

    const uint8_t crc = RDT_CRC8_Calculate(crc_data, crc_data_length);
    frame->crc = crc;

    uint16_t position = 0U;
    output[position++] = RDT_START_BYTE;

    if (!RDT_AppendByte(frame->type, output, output_capacity, &position) ||
        !RDT_AppendByte(frame->length, output, output_capacity, &position)) {
        return RDT_RESULT_BUFFER_TOO_SMALL;
    }

    for (uint8_t i = 0; i < frame->length; ++i) {
        if (!RDT_AppendByte(
                frame->payload[i],
                output,
                output_capacity,
                &position)) {
            return RDT_RESULT_BUFFER_TOO_SMALL;
        }
    }

    if (!RDT_AppendByte(frame->crc, output, output_capacity, &position)) {
        return RDT_RESULT_BUFFER_TOO_SMALL;
    }

    *output_length = position;
    return RDT_RESULT_OK;
}

void RDT_Parser_Init(RDT_Parser_t *parser) {
    if (parser != NULL) {
        RDT_Parser_Reset(parser);
    }
}

RDT_Result_t RDT_Parser_PushByte(
    RDT_Parser_t *parser,
    uint8_t received_byte,
    RDT_Frame_t *frame
) {
    if (parser == NULL || frame == NULL) {
        return RDT_RESULT_INVALID_FRAME;
    }

    if (parser->state == RDT_PARSER_WAIT_START) {
        if (received_byte == RDT_START_BYTE) {
            parser->state = RDT_PARSER_READ_TYPE;
            parser->escaped = false;
            parser->body_length = 0U;
        }

        return RDT_RESULT_IN_PROGRESS;
    }

    if (!parser->escaped && received_byte == RDT_START_BYTE) {
        RDT_Parser_Reset(parser);
        parser->state = RDT_PARSER_READ_TYPE;
        return RDT_RESULT_IN_PROGRESS;
    }

    if (parser->escaped) {
        parser->escaped = false;
    } else if (received_byte == RDT_ESCAPE_BYTE) {
        parser->escaped = true;
        return RDT_RESULT_IN_PROGRESS;
    }

    return RDT_Parser_ConsumeByte(parser, received_byte, frame);
}

RDT_Result_t RDT_Status_Decode(
    const uint8_t *payload,
    uint8_t payload_length,
    uint8_t *battery_percent,
    float *current_a,
    int32_t *speed_mm_s
) {
    if (payload == NULL || payload_length == 0 || payload_length != RDT_STATUS_LENGTH ||
        battery_percent == NULL || current_a == NULL || speed_mm_s == NULL) {
        return RDT_RESULT_INVALID_FRAME;
    }

    bool valid_battery = RDT_ParseBatteryPercent(&payload[0], battery_percent);
    bool valid_current = RDT_ParseCurrent(&payload[3], current_a);
    bool valid_speed   = RDT_ParseSpeed(&payload[9], speed_mm_s);

    if (!valid_battery || !valid_current || !valid_speed) {
        return RDT_RESULT_INVALID_FRAME;
    }

    return RDT_RESULT_OK;
}

RDT_Result_t RDT_Status_Encode(
    uint8_t battery_percent,
    float current_a,
    int32_t speed_mm_s,
    uint8_t *payload,
    uint8_t payload_capacity
) {
    if (payload == NULL || payload_capacity < RDT_STATUS_LENGTH) {
        return RDT_RESULT_INVALID_FRAME;
    }

    if (battery_percent > 100U ||
        !isfinite(current_a) || current_a < -99.99f || current_a > 99.99f ||
        speed_mm_s < -999 || speed_mm_s > 999) {
        return RDT_RESULT_INVALID_FRAME;
    }

    payload[0] = (uint8_t)(battery_percent / 100U) + '0';
    payload[1] = (uint8_t)((battery_percent / 10U) % 10U) + '0';
    payload[2] = (uint8_t)(battery_percent % 10U) + '0';

    const bool current_negative = current_a < 0.0f;
    const uint32_t current_scaled =
        (uint32_t)((current_negative ? -current_a : current_a) * 100.0f + 0.5f);
    if (current_scaled > 9999U) {
        return RDT_RESULT_INVALID_FRAME;
    }

    payload[3] = current_negative ? '-' : '+';
    payload[4] = (uint8_t)(current_scaled / 1000U) + '0';
    payload[5] = (uint8_t)((current_scaled / 100U) % 10U) + '0';
    payload[6] = '.';
    payload[7] = (uint8_t)((current_scaled / 10U) % 10U) + '0';
    payload[8] = (uint8_t)(current_scaled % 10U) + '0';

    const bool speed_negative = speed_mm_s < 0;
    const uint32_t speed_magnitude =
        (uint32_t)(speed_negative ? -speed_mm_s : speed_mm_s);
    payload[9] = speed_negative ? '-' : '+';
    payload[10] = (uint8_t)(speed_magnitude / 100U) + '0';
    payload[11] = (uint8_t)((speed_magnitude / 10U) % 10U) + '0';
    payload[12] = (uint8_t)(speed_magnitude % 10U) + '0';

    return RDT_RESULT_OK;
}

RDT_Result_t RDT_Command_Decode(
    const uint8_t *payload,
    uint8_t payload_length,
    uint8_t *motor_cmd,
    uint8_t *headlight_cmd,
    uint8_t *speed_mm_s
) {
    if (payload == NULL || payload_length == 0 || payload_length != RDT_CONTROL_LENGTH ||
        motor_cmd == NULL || headlight_cmd == NULL || speed_mm_s == NULL) {
        return RDT_RESULT_INVALID_FRAME;
    }

    bool valid_motor_cmd = RDT_Control_Motor_IsValid(payload[0]);
    bool valid_headlight_cmd = RDT_Control_Headlight_IsValid(payload[1]);

    if (!valid_motor_cmd || !valid_headlight_cmd ||
        payload[2] > RDT_CONTROL_MAX_SPEED_MM_S) {
        return RDT_RESULT_INVALID_FRAME;
    }

    *motor_cmd = payload[0];
    *headlight_cmd = payload[1];
    *speed_mm_s = payload[2];

    return RDT_RESULT_OK;
}

RDT_Result_t RDT_Command_Encode(
    uint8_t motor_cmd,
    uint8_t headlight_cmd,
    uint8_t speed_mm_s,
    uint8_t *payload,
    uint8_t payload_capacity
) {
    if (payload == NULL || payload_capacity < RDT_CONTROL_LENGTH) {
        return RDT_RESULT_INVALID_FRAME;
    }

    bool valid_motor_cmd = RDT_Control_Motor_IsValid(motor_cmd);
    bool valid_headlight_cmd = RDT_Control_Headlight_IsValid(headlight_cmd);

    if (!valid_motor_cmd || !valid_headlight_cmd ||
        speed_mm_s > RDT_CONTROL_MAX_SPEED_MM_S) {
        return RDT_RESULT_INVALID_FRAME;
    }

    payload[0] = motor_cmd;
    payload[1] = headlight_cmd;
    payload[2] = speed_mm_s;

    return RDT_RESULT_OK;
}

bool RDT_Control_Motor_IsValid(uint8_t control) {
    switch (control) {
        case RDT_CONTROL_FORWARD:
        case RDT_CONTROL_FORWARD_LEFT:
        case RDT_CONTROL_LEFT:
        case RDT_CONTROL_BACKWARD_LEFT:
        case RDT_CONTROL_BACKWARD:
        case RDT_CONTROL_BACKWARD_RIGHT:
        case RDT_CONTROL_RIGHT:
        case RDT_CONTROL_FORWARD_RIGHT:
        case RDT_CONTROL_STOP:
        case RDT_CONTROL_SYSTEM_FAULT:
        case RDT_CONTROL_FAILSAFE:
            return true;

        default:
            return false;
    }
}

bool RDT_Control_Headlight_IsValid(uint8_t control) {
    switch (control) {
        case RDT_CONTROL_HEADLIGHT_ON:
        case RDT_CONTROL_HEADLIGHT_OFF:
            return true;

        default:
            return false;
    }
}

/* --------------------------------------------------------------- */
