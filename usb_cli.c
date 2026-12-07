#include "usb_cli.h"

#if ESTC_USB_CLI_ENABLED

#include <string.h>
#include <stdbool.h>

#include "app_usbd.h"
#include "app_usbd_cdc_acm.h"
#include "app_usbd_serial_num.h"
#include "app_error.h"
#include "color_storage.h"

#define NRF_LOG_MODULE_NAME cli
#include "nrf_log.h"
#include "nrf_log_ctrl.h"
NRF_LOG_MODULE_REGISTER();

#define CLI_CDC_COMM_INTERFACE  2
#define CLI_CDC_DATA_INTERFACE  3
#define CLI_CDC_COMM_EPIN       NRF_DRV_USBD_EPIN3
#define CLI_CDC_DATA_EPIN       NRF_DRV_USBD_EPIN4
#define CLI_CDC_DATA_EPOUT      NRF_DRV_USBD_EPOUT4

#define CLI_READ_SIZE   1
#define CLI_CMD_SIZE    32
#define CLI_ARGS_COUNT  4
#define CLI_CMD_COUNT   3

#define CLI_ESC_INPUT   0
#define CLI_ESC_MODE    1
#define CLI_ESC_ARROW   2

#define CLI_CLEAR_LINE_SEQ      "\r\x1B[2K"
#define CLI_CLEAR_LINE_SEQ_LEN  (sizeof(CLI_CLEAR_LINE_SEQ) - 1)

#define CLI_TX_BUF_SIZE 256

typedef enum
{
    CLI_STATE_SLEEP = 0,
    CLI_STATE_RECEIVING,
    CLI_STATE_EXECUTION,
    CLI_STATE_COUNT
} cli_state_t;

typedef enum
{
    CLI_EVT_PORT_OPEN = 0,
    CLI_EVT_PORT_CLOSE,
    CLI_EVT_RX_CHAR,
    CLI_EVT_EXECUTE
} cli_event_t;

typedef void (*cli_state_handler_t)(cli_event_t event);
typedef void (*cli_cmd_handler_t)(char **argv, uint32_t argc);

typedef struct
{
    const char      *name;
    const char      *description;
    cli_cmd_handler_t handler;
} cli_command_t;

typedef struct
{
    cli_state_t    state;
    char           rx_byte[CLI_READ_SIZE];
    char           cmd_buffer[CLI_CMD_SIZE];
    char           last_cmd[CLI_CMD_SIZE];
    uint8_t        cmd_len;
    uint8_t        esc_state;
    bool           cmd_overflow;
    volatile bool  cmd_ready;
} cli_context_t;

static cli_context_t m_cli =
{
    .state       = CLI_STATE_SLEEP,
    .esc_state   = CLI_ESC_INPUT,
    .cmd_len     = 0,
    .cmd_overflow = false,
    .cmd_ready   = false,
};

static hsv_t *m_p_hsv = NULL;

/* Non-blocking TX ring buffer */
static uint8_t  m_tx_buf[CLI_TX_BUF_SIZE];
static uint16_t m_tx_head = 0;   /* write index */
static uint16_t m_tx_tail = 0;   /* read index */

static void cli_fsm(cli_event_t event);
static void cli_state_sleep(cli_event_t event);
static void cli_state_receiving(cli_event_t event);
static void cli_state_execution(cli_event_t event);

static void cli_execute(char *command);
static void cli_cmd_rgb(char **argv, uint32_t argc);
static void cli_cmd_hsv(char **argv, uint32_t argc);
static void cli_cmd_help(char **argv, uint32_t argc);

static void cli_queue_tx(const char *s, size_t len);
static void cli_queue_str(const char *s);
static void cli_tx_flush(void);
static void cli_erase_input(void);
static bool cli_parse_uint(const char *s, uint32_t min, uint32_t max, uint32_t *out);

static void cli_usb_ev_handler(app_usbd_class_inst_t const *p_inst, app_usbd_cdc_acm_user_event_t event);

static const cli_command_t m_commands[CLI_CMD_COUNT] =
{
    { "RGB",  "RGB <red> <green> <blue> - set current color (0..255)", cli_cmd_rgb  },
    { "HSV",  "HSV <hue> <saturation> <value> - set current color (H 0..359, S/V 0..100)", cli_cmd_hsv  },
    { "help", "help - print information about supported commands", cli_cmd_help },
};

static const cli_state_handler_t m_state_handlers[CLI_STATE_COUNT] =
{
    cli_state_sleep,
    cli_state_receiving,
    cli_state_execution,
};

APP_USBD_CDC_ACM_GLOBAL_DEF(m_app_cdc_acm_cli, cli_usb_ev_handler, CLI_CDC_COMM_INTERFACE, CLI_CDC_DATA_INTERFACE,
                            CLI_CDC_COMM_EPIN, CLI_CDC_DATA_EPIN, CLI_CDC_DATA_EPOUT, APP_USBD_CDC_COMM_PROTOCOL_NONE);

/* ---- TX ring buffer (non-blocking, main-loop only) -------------------- */

static void cli_queue_tx(const char *s, size_t len)
{
    if (s == NULL || len == 0) return;
    for (size_t i = 0; i < len; i++)
    {
        uint16_t next = (uint16_t)((m_tx_head + 1u) % CLI_TX_BUF_SIZE);
        if (next == m_tx_tail)
        {
            /* buffer full: drop (or could block); dropping is safer than deadlock */
            return;
        }
        m_tx_buf[m_tx_head] = (uint8_t)s[i];
        m_tx_head = next;
    }
}

static void cli_queue_str(const char *s)
{
    if (s != NULL) cli_queue_tx(s, strlen(s));
}

static void cli_tx_flush(void)
{
    while (m_tx_tail != m_tx_head)
    {
        uint16_t avail = (uint16_t)((m_tx_head >= m_tx_tail)
                                    ? (m_tx_head - m_tx_tail)
                                    : (CLI_TX_BUF_SIZE - m_tx_tail));
        ret_code_t ret = app_usbd_cdc_acm_write(&m_app_cdc_acm_cli, &m_tx_buf[m_tx_tail], avail);
        if (ret == NRF_SUCCESS)
        {
            m_tx_tail = (uint16_t)((m_tx_tail + avail) % CLI_TX_BUF_SIZE);
        }
        else
        {
            break; /* BUSY: try again next main-loop iteration */
        }
    }
}

static void cli_erase_input(void)
{
    if (m_cli.cmd_len > 0)
    {
        cli_queue_str(CLI_CLEAR_LINE_SEQ);
        m_cli.cmd_len = 0;
    }
    m_cli.cmd_overflow = false;
}

/* ---- FSM -------------------------------------------------------------- */

static void cli_fsm(cli_event_t event)
{
    if (event == CLI_EVT_PORT_CLOSE)
    {
        m_cli.state = CLI_STATE_SLEEP;
        return;
    }
    m_state_handlers[m_cli.state](event);
}

static void cli_state_sleep(cli_event_t event)
{
    if (event != CLI_EVT_PORT_OPEN) return;

    m_cli.esc_state    = CLI_ESC_INPUT;
    m_cli.cmd_len      = 0;
    m_cli.cmd_overflow = false;
    m_cli.cmd_ready    = false;
    m_cli.state        = CLI_STATE_RECEIVING;

    (void)app_usbd_cdc_acm_read(&m_app_cdc_acm_cli, m_cli.rx_byte, CLI_READ_SIZE);
}

static void cli_state_receiving(cli_event_t event)
{
    if (event != CLI_EVT_RX_CHAR) return;

    char ch = m_cli.rx_byte[0];

    if (m_cli.esc_state == CLI_ESC_MODE)
    {
        m_cli.esc_state = (ch == '[') ? CLI_ESC_ARROW : CLI_ESC_INPUT;
        return;
    }
    if (m_cli.esc_state == CLI_ESC_ARROW)
    {
        m_cli.esc_state = CLI_ESC_INPUT;

        if (ch == 'A' && m_cli.last_cmd[0] != '\0')
        {
            if (m_cli.cmd_len > 0)
            {
                cli_queue_str(CLI_CLEAR_LINE_SEQ);
            }
            strncpy(m_cli.cmd_buffer, m_cli.last_cmd, CLI_CMD_SIZE - 1);
            m_cli.cmd_buffer[CLI_CMD_SIZE - 1] = '\0';
            m_cli.cmd_len      = (uint8_t)strlen(m_cli.cmd_buffer);
            m_cli.cmd_overflow = false;
            cli_queue_str(m_cli.cmd_buffer);
        }
        else if (ch == 'B')
        {
            cli_erase_input();
        }
        return;
    }

    switch (ch)
    {
        case 0x1B:
            m_cli.esc_state = CLI_ESC_MODE;
            break;

        case '\r':
        case '\n':
            cli_queue_str("\r\n");
            if (m_cli.cmd_len > 0)
            {
                m_cli.cmd_buffer[m_cli.cmd_len] = '\0';
                m_cli.cmd_len   = 0;
                m_cli.cmd_ready = true;
                m_cli.state     = CLI_STATE_EXECUTION;
            }
            break;

        case '\b':
        case 0x7F:
            if (m_cli.cmd_len > 0)
            {
                m_cli.cmd_len--;
                m_cli.cmd_overflow = false;
                cli_queue_str("\b \b");
            }
            break;

        default:
            if (ch >= 0x20 && ch < 0x7F)
            {
                /* echo via TX ring, not directly from ISR */
                cli_queue_tx(&ch, 1);

                if (!m_cli.cmd_ready && m_cli.cmd_len < (CLI_CMD_SIZE - 1))
                {
                    m_cli.cmd_buffer[m_cli.cmd_len++] = ch;
                }
                else
                {
                    m_cli.cmd_overflow = true;
                }
            }
            break;
    }
}

static void cli_state_execution(cli_event_t event)
{
    if (event != CLI_EVT_EXECUTE) return;

    if (m_cli.cmd_overflow)
    {
        cli_queue_str("Unknown command\r\n");
        m_cli.cmd_len      = 0;
        m_cli.cmd_overflow = false;
    }
    else
    {
        cli_execute(m_cli.cmd_buffer);
    }

    m_cli.cmd_ready = false;
    m_cli.state     = CLI_STATE_RECEIVING;
}

/* ---- command parsing -------------------------------------------------- */

static bool cli_parse_uint(const char *s, uint32_t min, uint32_t max, uint32_t *out)
{
    if (s == NULL || out == NULL || s[0] == '\0' || min > max) return false;

    uint32_t v = 0;
    for (uint32_t i = 0; s[i] != '\0'; i++)
    {
        if (s[i] < '0' || s[i] > '9') return false;
        v = v * 10u + (uint32_t)(s[i] - '0');
        if (v > max) return false;
    }
    if (v < min) return false;
    *out = v;
    return true;
}

static void cli_execute(char *command)
{
    strncpy(m_cli.last_cmd, command, CLI_CMD_SIZE - 1);
    m_cli.last_cmd[CLI_CMD_SIZE - 1] = '\0';

    char *argv[CLI_ARGS_COUNT] = { NULL };
    uint32_t argc = 0;
    char *tok = strtok(command, " ");
    while (tok != NULL && argc < CLI_ARGS_COUNT)
    {
        argv[argc++] = tok;
        tok = strtok(NULL, " ");
    }

    if (argc == 0) return;

    for (uint32_t i = 0; i < CLI_CMD_COUNT; i++)
    {
        if (strcmp(argv[0], m_commands[i].name) == 0)
        {
            m_commands[i].handler(argv, argc);
            return;
        }
    }

    cli_queue_str("Unknown command\r\n");
}

static void cli_cmd_rgb(char **argv, uint32_t argc)
{
    if (argc != 4)
    {
        cli_queue_str("Unknown command\r\n");
        return;
    }

    uint32_t r, g, b;
    if (!cli_parse_uint(argv[1], 0, 255, &r) ||
        !cli_parse_uint(argv[2], 0, 255, &g) ||
        !cli_parse_uint(argv[3], 0, 255, &b))
    {
        cli_queue_str("Unknown command\r\n");
        return;
    }

    *m_p_hsv = rgb_to_hsv((uint8_t)r, (uint8_t)g, (uint8_t)b);
    color_storage_save(*m_p_hsv);

    char buf[64];
    snprintf(buf, sizeof(buf), "Color set to R=%lu G=%lu B=%lu\r\n",
             (unsigned long)r, (unsigned long)g, (unsigned long)b);
    cli_queue_str(buf);

    NRF_LOG_INFO("CLI RGB -> H=%d S=%d V=%d", m_p_hsv->hue, m_p_hsv->saturation, m_p_hsv->value);
}

static void cli_cmd_hsv(char **argv, uint32_t argc)
{
    if (argc != 4)
    {
        cli_queue_str("Unknown command\r\n");
        return;
    }

    uint32_t h, s, v;
    if (!cli_parse_uint(argv[1], 0, HUE_MAX - 1, &h) ||
        !cli_parse_uint(argv[2], 0, PERCENT_MAX, &s) ||
        !cli_parse_uint(argv[3], 0, PERCENT_MAX, &v))
    {
        cli_queue_str("Unknown command\r\n");
        return;
    }

    m_p_hsv->hue        = (uint16_t)h;
    m_p_hsv->saturation = (uint8_t)s;
    m_p_hsv->value      = (uint8_t)v;
    color_storage_save(*m_p_hsv);

    char buf[64];
    snprintf(buf, sizeof(buf), "Color set to H=%lu S=%lu V=%lu\r\n",
             (unsigned long)h, (unsigned long)s, (unsigned long)v);
    cli_queue_str(buf);

    NRF_LOG_INFO("CLI HSV -> H=%d S=%d V=%d", m_p_hsv->hue, m_p_hsv->saturation, m_p_hsv->value);
}

static void cli_cmd_help(char **argv, uint32_t argc)
{
    (void)argv;
    if (argc != 1)
    {
        cli_queue_str("Unknown command\r\n");
        return;
    }

    cli_queue_str("Supported commands:\r\n");
    for (uint32_t i = 0; i < CLI_CMD_COUNT; i++)
    {
        cli_queue_str(m_commands[i].description);
        cli_queue_str("\r\n");
    }
}

/* ---- USB event handler ------------------------------------------------ */

static void cli_usb_ev_handler(app_usbd_class_inst_t const *p_inst, app_usbd_cdc_acm_user_event_t event)
{
    (void)p_inst;
    switch (event)
    {
        case APP_USBD_CDC_ACM_USER_EVT_PORT_OPEN:
            cli_fsm(CLI_EVT_PORT_OPEN);
            break;

        case APP_USBD_CDC_ACM_USER_EVT_PORT_CLOSE:
            cli_fsm(CLI_EVT_PORT_CLOSE);
            break;

        case APP_USBD_CDC_ACM_USER_EVT_RX_DONE:
        {
            ret_code_t ret;
            do
            {
                size_t size = app_usbd_cdc_acm_rx_size(&m_app_cdc_acm_cli);
                if (size > 0)
                {
                    cli_fsm(CLI_EVT_RX_CHAR);
                }
                ret = app_usbd_cdc_acm_read(&m_app_cdc_acm_cli, m_cli.rx_byte, CLI_READ_SIZE);
            } while (ret == NRF_SUCCESS);
            break;
        }

        default:
            break;
    }
}

/* ---- public API ------------------------------------------------------- */


void usb_cli_init(hsv_t *p_hsv)
{
    m_p_hsv = p_hsv;

    ret_code_t err = app_usbd_class_append(app_usbd_cdc_acm_class_inst_get(&m_app_cdc_acm_cli));
    if (err != NRF_SUCCESS)
    {
        NRF_LOG_ERROR("app_usbd_class_append(cli) failed: %d", err);
        return;
    }

    NRF_LOG_INFO("USB CLI class added (IF %d/%d)", CLI_CDC_COMM_INTERFACE, CLI_CDC_DATA_INTERFACE);
}

void usb_cli_process(void)
{
    /* Send pending TX bytes (main loop only, non-blocking) */
    cli_tx_flush();

    /* Execute a fully-received command */
    if (m_cli.state == CLI_STATE_EXECUTION && m_cli.cmd_ready)
    {
        cli_fsm(CLI_EVT_EXECUTE);
    }
}

#endif /* ESTC_USB_CLI_ENABLED */