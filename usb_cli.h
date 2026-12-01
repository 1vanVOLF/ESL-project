#ifndef USB_CLI_H
#define USB_CLI_H

#include "hsv_color.h"

#if ESTC_USB_CLI_ENABLED

void usb_cli_init(hsv_t *p_hsv);
void usb_cli_process(void);

#endif /* ESTC_USB_CLI_ENABLED */

#endif /* USB_CLI_H */