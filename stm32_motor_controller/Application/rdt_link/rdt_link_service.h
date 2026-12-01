#ifndef RDT_LINK_RDT_LINK_SERVICE_H_
#define RDT_LINK_RDT_LINK_SERVICE_H_

#include "stm32f4xx_hal.h"
#include "rdt_protocol.h"

/* ------------------ Public Link APIs ------------------ */

HAL_StatusTypeDef Link_Init(void);

void Link_HandleRxCplt(void);

void Link_HandleTxCplt(void);

RDT_Result_t Link_RxProcess(void);

RDT_Result_t Link_TxProcess(void);

/* ------------------------------------------------------ */

#endif /* RDT_LINK_RDT_LINK_SERVICE_H_ */
