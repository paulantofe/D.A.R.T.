/**
 * @file    rdt_link_service.h
 * @brief   Public API for the STM32 RDT link service.
 * @details Owns the USART1 RDT transport, including interrupt-driven byte
 *          reception, bounded frame processing, asynchronous transmission,
 *          handshake supervision, control dispatch, and periodic status
 *          reporting.
 *
 * @note    The service must be initialized after the system-state, lighting,
 *          and motion services required by its control and fault paths.
 * @note    USART1 must be reserved for RDT traffic. Diagnostic text must not
 *          be transmitted on this UART while the service is active.
 * @note    The UART completion callbacks are intended for interrupt context.
 *          They only enqueue or release transport state; protocol processing
 *          is performed by the super loop.
 */

#ifndef RDT_LINK_RDT_LINK_SERVICE_H_
#define RDT_LINK_RDT_LINK_SERVICE_H_

#include "stm32f4xx_hal.h"
#include "rdt_protocol.h"

/* ------------------ Public RDT Link APIs ------------------ */

/**
 * @brief Initialize the RDT link service.
 * @details Configures USART1, initializes the protocol parser and transport
 *          buffers, and arms one-byte interrupt-driven reception. The link
 *          starts in the handshake state and requests the boot system state.
 * @retval HAL_OK      USART1 and interrupt-driven reception initialized.
 * @retval HAL_ERROR   UART configuration or receive arming failed.
 * @retval HAL_BUSY    UART configuration or receive arming is busy.
 * @note    Call this API once before any other link-service API.
 */
HAL_StatusTypeDef Link_Init(void);

/**
 * @brief Complete one UART receive operation.
 * @details Enqueues the received byte and immediately re-arms the next
 *          one-byte receive operation. If the receive queue is full, the
 *          service records an overflow for recovery by Link_RxProcess().
 * @note    Call only from HAL_UART_RxCpltCallback() for USART1.
 * @note    This API performs only bounded interrupt-context work and does not
 *          parse or dispatch complete RDT frames.
 */
void Link_HandleRxCplt(void);

/**
 * @brief Complete one UART transmit operation.
 * @details Releases the asynchronous transmit buffer so the next RDT frame
 *          can be sent.
 * @note    Call only from HAL_UART_TxCpltCallback() for USART1.
 */
void Link_HandleTxCplt(void);

/**
 * @brief Process received RDT bytes and dispatch complete frames.
 * @details Drains a bounded number of bytes from the receive queue, feeds
 *          them to the shared RDT parser, validates complete frames, handles
 *          handshake responses, and dispatches valid control commands.
 *          Queue overflow and receive re-arm failures enter failsafe
 *          recovery.
 * @retval RDT_RESULT_IN_PROGRESS No complete frame was processed.
 * @retval RDT_RESULT_FRAME_READY A complete valid frame was processed.
 * @retval RDT_RESULT_INVALID_FRAME A frame, queue, or receive path failed.
 * @note    Call repeatedly from the application super loop, never from an
 *          interrupt callback.
 */
RDT_Result_t Link_RxProcess(void);

/**
 * @brief Run link transmission and watchdog processing.
 * @details Sends periodic handshake requests until the ESP32 responds,
 *          supervises the handshake and control watchdogs, and periodically
 *          transmits the latest battery, current, and speed status while the
 *          link is online.
 * @retval RDT_RESULT_OK A frame was transmitted successfully.
 * @retval RDT_RESULT_IN_PROGRESS No transmission was due.
 * @retval RDT_RESULT_BUSY The UART transmit path is busy.
 * @retval RDT_RESULT_INVALID_FRAME A watchdog or frame operation failed.
 * @note    Call repeatedly from the application super loop, never from an
 *          interrupt callback.
 */
RDT_Result_t Link_TxProcess(void);

/* --------------------------------------------------------- */

#endif /* RDT_LINK_RDT_LINK_SERVICE_H_ */
