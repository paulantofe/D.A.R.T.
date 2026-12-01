#include "rdt_link_service.h"
#include "rdt_protocol.h"
#include <stdbool.h>

/* ------------------ Static Service Instances ------------------ */

static RDT_Parser_t link_parser;
static bool is_initialized;

/* -------------------------------------------------------------- */


/* ------------------ Public APIs Implementation ------------------ */

HAL_StatusTypeDef Link_Init(void) {
	HAL_StatusTypeDef status;

	is_initialized = false;

	status = UART_Config();
	if (status != HAL_OK) {
		return status;
	}

    RDT_Parser_Init(&link_parser);

    is_initialized = true;

	return HAL_OK;
}

/* ---------------------------------------------------------------- */
