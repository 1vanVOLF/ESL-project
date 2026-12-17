#include "logs.h"

#include "app_error.h"
#include "app_usbd.h"
#include "app_usbd_cdc_acm.h"
#include "app_usbd_serial_num.h"
#include "nrf_drv_usbd.h"
#include "nrf_log.h"
#include "nrf_log_ctrl.h"
#include "nrf_log_backend_interface.h"
#include "nrf_log_backend_serial.h"
#include "nrfx_usbd.h"

#define LOG_TX_BUF_SIZE 1024

static bool m_log_port_open;
static bool m_log_tx_busy;
static uint16_t m_log_tx_size;
static uint16_t m_log_tx_head;
static uint16_t m_log_tx_tail;
static uint16_t m_log_entry_start;
static bool m_log_entry_overflow;
static uint8_t m_log_tx_buf[LOG_TX_BUF_SIZE];
static uint8_t m_log_format_buf[LOG_BACKEND_USB_TMP_BUFFER_SIZE];

static void log_usb_user_event_handler(app_usbd_class_inst_t const *p_inst,
                                       app_usbd_cdc_acm_user_event_t event);
static void log_backend_put(nrf_log_backend_t const *p_backend, nrf_log_entry_t *p_entry);
static void log_backend_flush(nrf_log_backend_t const *p_backend);
static void log_backend_panic_set(nrf_log_backend_t const *p_backend);
static void log_backend_write(void const *p_context, char const *p_buffer, size_t length);
static void log_tx_process(void);

static const nrf_log_backend_api_t m_log_backend_api =
{
    .put = log_backend_put,
    .flush = log_backend_flush,
    .panic_set = log_backend_panic_set,
};

NRF_LOG_BACKEND_DEF(m_log_backend, m_log_backend_api, NULL);

APP_USBD_CDC_ACM_GLOBAL_DEF(m_log_cdc_acm,
                            log_usb_user_event_handler,
                            LOG_BACKEND_USB_CDC_ACM_COMM_INTERFACE,
                            LOG_BACKEND_USB_CDC_ACM_DATA_INTERFACE,
                            NRFX_USBD_EPIN(LOG_BACKEND_USB_CDC_ACM_COMM_EPIN),
                            NRFX_USBD_EPIN(LOG_BACKEND_USB_CDC_ACM_DATA_EPIN),
                            NRFX_USBD_EPOUT(LOG_BACKEND_USB_CDC_ACM_DATA_EPOUT),
                            APP_USBD_CDC_COMM_PROTOCOL_AT_V250);

/* Управляет запуском и остановкой USB-устройства по событиям питания; вызывается USB-драйвером. */
static void usbd_user_event_handler(app_usbd_event_type_t event)
{
    switch (event)
    {
        case APP_USBD_EVT_STOPPED:
            app_usbd_disable();
            break;
        case APP_USBD_EVT_POWER_DETECTED:
            if (!nrf_drv_usbd_is_enabled())
            {
                app_usbd_enable();
            }
            break;
        case APP_USBD_EVT_POWER_REMOVED:
            app_usbd_stop();
            break;
        case APP_USBD_EVT_POWER_READY:
            if (!nrf_drv_usbd_is_started())
            {
                app_usbd_start();
            }
            break;
        default:
            break;
    }
}

static const app_usbd_config_t m_usbd_config =
{
    .ev_state_proc = usbd_user_event_handler,
};

/* Копирует форматируемые байты журнала в кольцевой буфер для передачи через USB CDC. */
static void log_backend_write(void const *p_context, char const *p_buffer, size_t length)
{
    (void)p_context;

    if (!m_log_port_open || m_log_entry_overflow)
    {
        return;
    }

    for (size_t i = 0; i < length; i++)
    {
        uint16_t next = (uint16_t)((m_log_tx_head + 1u) % LOG_TX_BUF_SIZE);
        if (next == m_log_tx_tail)
        {
            m_log_entry_overflow = true;
            return;
        }

        m_log_tx_buf[m_log_tx_head] = (uint8_t)p_buffer[i];
        m_log_tx_head = next;
    }
}

/* Форматирует запись NRF_LOG и добавляет ее в буфер, откатывая запись при переполнении. */
static void log_backend_put(nrf_log_backend_t const *p_backend, nrf_log_entry_t *p_entry)
{
    m_log_entry_start = m_log_tx_head;
    m_log_entry_overflow = false;

    nrf_log_backend_serial_put(p_backend,
                               p_entry,
                               m_log_format_buf,
                               sizeof(m_log_format_buf),
                               log_backend_write);

    if (m_log_entry_overflow)
    {
        m_log_tx_head = m_log_entry_start;
    }
}

/* Реализует операцию сброса backend журнала; передача буфера выполняется в logs_process. */
static void log_backend_flush(nrf_log_backend_t const *p_backend)
{
    (void)p_backend;
}

/* Обрабатывает запрос аварийного режима backend; в текущей конфигурации дополнительных действий нет. */
static void log_backend_panic_set(nrf_log_backend_t const *p_backend)
{
    (void)p_backend;
}

/* Обновляет состояние USB-канала и буфера по событиям CDC; вызывается USB CDC-драйвером. */
static void log_usb_user_event_handler(app_usbd_class_inst_t const *p_inst,
                                       app_usbd_cdc_acm_user_event_t event)
{
    (void)p_inst;

    switch (event)
    {
        case APP_USBD_CDC_ACM_USER_EVT_PORT_OPEN:
            m_log_port_open = true;
            break;

        case APP_USBD_CDC_ACM_USER_EVT_PORT_CLOSE:
            m_log_port_open = false;
            m_log_tx_busy = false;
            m_log_tx_head = 0;
            m_log_tx_tail = 0;
            m_log_tx_size = 0;
            break;

        case APP_USBD_CDC_ACM_USER_EVT_TX_DONE:
            if (m_log_tx_busy)
            {
                m_log_tx_tail = (uint16_t)((m_log_tx_tail + m_log_tx_size) % LOG_TX_BUF_SIZE);
                m_log_tx_busy = false;
                m_log_tx_size = 0;
            }
            break;

        default:
            break;
    }
}

/* Отправляет очередную порцию журнала через USB CDC, если порт открыт и передача свободна. */
static void log_tx_process(void)
{
    if (!m_log_port_open || m_log_tx_busy || m_log_tx_head == m_log_tx_tail)
    {
        return;
    }

    uint16_t available = (uint16_t)((m_log_tx_head >= m_log_tx_tail)
                                    ? (m_log_tx_head - m_log_tx_tail)
                                    : (LOG_TX_BUF_SIZE - m_log_tx_tail));
    if (available > NRF_DRV_USBD_EPSIZE)
    {
        available = NRF_DRV_USBD_EPSIZE;
    }

    m_log_tx_size = available;
    ret_code_t err_code = app_usbd_cdc_acm_write(&m_log_cdc_acm,
                                                  &m_log_tx_buf[m_log_tx_tail],
                                                  available);
    if (err_code == NRF_SUCCESS)
    {
        m_log_tx_busy = true;
    }
    else if ((err_code != NRF_ERROR_BUSY) && (err_code != NRF_ERROR_INVALID_STATE))
    {
        APP_ERROR_CHECK(err_code);
    }
}

/* Инициализирует NRF_LOG, USB CDC и USB backend для вывода журналов через последовательный порт. */
void logs_init(void)
{
    ret_code_t err_code = NRF_LOG_INIT(NULL);
    APP_ERROR_CHECK(err_code);

    app_usbd_serial_num_generate();
    err_code = app_usbd_init(&m_usbd_config);
    APP_ERROR_CHECK(err_code);

    err_code = app_usbd_class_append(app_usbd_cdc_acm_class_inst_get(&m_log_cdc_acm));
    APP_ERROR_CHECK(err_code);

    err_code = app_usbd_power_events_enable();
    APP_ERROR_CHECK(err_code);

    if (nrf_log_backend_add(&m_log_backend, NRF_LOG_SEVERITY_DEBUG) < 0)
    {
        APP_ERROR_CHECK(NRF_ERROR_NO_MEM);
    }
    nrf_log_backend_enable(&m_log_backend);
}

/* Обрабатывает очередь событий USB, записи NRF_LOG и передачу буфера; вызывается в основном цикле. */
void logs_process(void)
{
    (void)app_usbd_event_queue_process();

    NRF_LOG_PROCESS();
    log_tx_process();
}