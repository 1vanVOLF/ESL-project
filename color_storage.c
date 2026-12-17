#include "color_storage.h"

#include <string.h>

#include "nrfx_nvmc.h"

#define NRF_LOG_MODULE_NAME cstor
#include "nrf_log.h"
#include "nrf_log_ctrl.h"
NRF_LOG_MODULE_REGISTER();


#define ERASED_WORD   0xFFFFFFFFUL

#define RECORD_MAGIC  0xC01A5AFEUL

#define NVMC_WAIT_MAX_ITERATIONS   1000000UL

#define NAMED_COLOR_PAGE_ADDR      (COLOR_STORAGE_START_ADDR - COLOR_STORAGE_PAGE_SIZE)
#define NAMED_COLOR_PAGE_END_ADDR  (NAMED_COLOR_PAGE_ADDR + COLOR_STORAGE_PAGE_SIZE)
#define NAMED_COLOR_RECORD_MAGIC   0xC010A5E1UL


typedef struct
{
    uint32_t magic;
    hsv_t    color;
} stored_record_t;

#define RECORD_SIZE_WORDS   (sizeof(stored_record_t) / sizeof(uint32_t))

_Static_assert(sizeof(hsv_t) == sizeof(uint32_t),
               "hsv_t must pack into exactly one flash word");
_Static_assert(sizeof(stored_record_t) % sizeof(uint32_t) == 0,
               "stored_record_t must be a whole number of flash words");

static uint32_t m_next_free_addr = COLOR_STORAGE_START_ADDR;

typedef struct
{
    uint32_t magic;
    uint32_t generation;
    uint32_t checksum;
    uint32_t count;
    color_storage_named_color_t colors[COLOR_STORAGE_NAMED_COLOR_MAX];
} named_color_snapshot_t;

_Static_assert(sizeof(color_storage_named_color_t) % sizeof(uint32_t) == 0, "named color record must be a whole number of flash words");
_Static_assert(sizeof(named_color_snapshot_t) % sizeof(uint32_t) == 0, "named color snapshot must be a whole number of flash words");
_Static_assert(NAMED_COLOR_PAGE_END_ADDR == COLOR_STORAGE_START_ADDR, "named color page must not overlap current color storage");

static named_color_snapshot_t m_named_colors;
static uint32_t m_named_next_free_addr = NAMED_COLOR_PAGE_ADDR;
static bool m_named_colors_loaded;

/* Ожидает завершения операции NVMC с ограничением по времени; используется при чтении/записи флеш-памяти. */
static bool wait_for_nvmc_ready(void)
{
    for (uint32_t i = 0; i < NVMC_WAIT_MAX_ITERATIONS; i++)
    {
        if (nrfx_nvmc_write_done_check())
        {
            return true;
        }
    }
    return false;
}

/* Проверяет, содержит ли слово флеш-памяти значение стертой ячейки. */
static bool slot_is_erased(uint32_t word)
{
    return (word == ERASED_WORD);
}

/* Стирает страницы хранилища текущего цвета и сбрасывает указатель записи. */
static void erase_storage_area(void)
{
    NRF_LOG_WARNING("Storage area full - erasing %d page(s)", COLOR_STORAGE_PAGE_COUNT);

    for (uint32_t page = 0; page < COLOR_STORAGE_PAGE_COUNT; page++)
    {
        uint32_t page_addr = COLOR_STORAGE_START_ADDR + (page * COLOR_STORAGE_PAGE_SIZE);
        nrfx_nvmc_page_erase(page_addr);
        if (!wait_for_nvmc_ready())
        {
            NRF_LOG_ERROR("NVMC erase timed out at 0x%X", page_addr);
            return;
        }
    }

    m_next_free_addr = COLOR_STORAGE_START_ADDR;
}

/* Загружает последний сохраненный цвет из флеш-памяти; вызывается при запуске для восстановления HSV. */
bool color_storage_load(hsv_t *p_hsv)
{
    bool found_any = false;
    hsv_t latest = {0};
    uint32_t next_free = COLOR_STORAGE_START_ADDR;

    for (uint32_t addr = COLOR_STORAGE_START_ADDR;
         addr + sizeof(stored_record_t) <= COLOR_STORAGE_END_ADDR;
         addr += sizeof(stored_record_t))
    {
        uint32_t magic = *(volatile uint32_t *)addr;

        if (slot_is_erased(magic))
        {
            next_free = addr;
            break;
        }

        if (magic == RECORD_MAGIC)
        {
            uint32_t raw_color = *(volatile uint32_t *)(addr + sizeof(uint32_t));
            hsv_t candidate;
            memcpy(&candidate, &raw_color, sizeof(candidate));

            latest = candidate;
            found_any = true;
            next_free = addr + sizeof(stored_record_t);
        }
        else
        {
            NRF_LOG_WARNING("Unexpected data at 0x%X - ignoring saved color", addr);
            found_any = false;
            break;
        }
    }

    m_next_free_addr = next_free;

    if (found_any)
    {
        *p_hsv = latest;
        NRF_LOG_INFO("Loaded saved color: H=%d S=%d V=%d", latest.hue, latest.saturation, latest.value);
    }
    else
    {
        NRF_LOG_INFO("No saved color found, caller will use the default");
    }

    return found_any;
}

/* Добавляет текущий HSV в журнал флеш-памяти; используется CLI и обработчиком кнопки для сохранения цвета. */
void color_storage_save(hsv_t hsv)
{
    stored_record_t record;
    record.magic = RECORD_MAGIC;
    record.color = hsv;

    if (m_next_free_addr + sizeof(stored_record_t) > COLOR_STORAGE_END_ADDR)
    {
        erase_storage_area();

        if (m_next_free_addr + sizeof(stored_record_t) > COLOR_STORAGE_END_ADDR)
        {
            NRF_LOG_ERROR("Cannot save color - storage area unusable");
            return;
        }
    }

    uint32_t words[RECORD_SIZE_WORDS];
    memcpy(words, &record, sizeof(record));

    for (uint32_t i = 0; i < RECORD_SIZE_WORDS; i++)
    {
        uint32_t addr = m_next_free_addr + (i * sizeof(uint32_t));

        if (!nrfx_nvmc_word_writable_check(addr, words[i]))
        {
            erase_storage_area();

            if (m_next_free_addr + sizeof(stored_record_t) > COLOR_STORAGE_END_ADDR ||
                !nrfx_nvmc_word_writable_check(m_next_free_addr + (i * sizeof(uint32_t)), words[i]))
            {
                NRF_LOG_ERROR("Cannot save color - slot still not writable");
                return;
            }
            addr = m_next_free_addr + (i * sizeof(uint32_t));
        }

        nrfx_nvmc_word_write(addr, words[i]);
        if (!wait_for_nvmc_ready())
        {
            NRF_LOG_ERROR("NVMC write timed out at 0x%X", addr);
            return;
        }
    }

    NRF_LOG_INFO("Saved color H=%d S=%d V=%d at 0x%X", hsv.hue, hsv.saturation, hsv.value, m_next_free_addr);

    m_next_free_addr += sizeof(stored_record_t);
}

/* Проверяет формат имени сохраненного цвета; используется перед чтением и изменением списка цветов. */
static bool named_color_name_valid(const char *name)
{
    if (name == NULL || name[0] == '\0') return false;

    uint32_t length = 0;
    for (; name[length] != '\0'; length++)
    {
        char ch = name[length];
        if (length >= COLOR_STORAGE_NAME_MAX_LENGTH ||
            !((ch >= 'a' && ch <= 'z') ||
              (ch >= 'A' && ch <= 'Z') ||
              (ch >= '0' && ch <= '9') ||
              ch == '_' || ch == '-'))
        {
            return false;
        }
    }

    return true;
}

/* Вычисляет контрольную сумму снимка списка именованных цветов для проверки целостности. */
static uint32_t named_color_checksum(const named_color_snapshot_t *p_snapshot)
{
    uint32_t checksum = 2166136261UL;
    const uint8_t *sections[] =
    {
        (const uint8_t *)&p_snapshot->generation,
        (const uint8_t *)&p_snapshot->count,
        (const uint8_t *)p_snapshot->colors
    };
    const size_t lengths[] =
    {
        sizeof(p_snapshot->generation),
        sizeof(p_snapshot->count),
        sizeof(p_snapshot->colors)
    };

    for (size_t section = 0; section < (sizeof(lengths) / sizeof(lengths[0])); section++)
    {
        for (size_t i = 0; i < lengths[section]; i++)
        {
            checksum ^= sections[section][i];
            checksum *= 16777619UL;
        }
    }

    return checksum;
}

/* Проверяет метаданные, контрольную сумму и уникальность имен снимка из флеш-памяти. */
static bool named_color_snapshot_valid(const named_color_snapshot_t *p_snapshot)
{
    if (p_snapshot->magic != NAMED_COLOR_RECORD_MAGIC ||
        p_snapshot->count > COLOR_STORAGE_NAMED_COLOR_MAX ||
        p_snapshot->checksum != named_color_checksum(p_snapshot))
    {
        return false;
    }

    for (uint32_t i = 0; i < p_snapshot->count; i++)
    {
        if (!named_color_name_valid(p_snapshot->colors[i].name))
        {
            return false;
        }
        for (uint32_t j = 0; j < i; j++)
        {
            if (strcmp(p_snapshot->colors[i].name, p_snapshot->colors[j].name) == 0)
            {
                return false;
            }
        }
    }

    return true;
}

/* Однократно загружает последний корректный снимок именованных цветов; вызывается API списка цветов. */
static void named_colors_load(void)
{
    if (m_named_colors_loaded) return;

    memset(&m_named_colors, 0, sizeof(m_named_colors));
    m_named_next_free_addr = NAMED_COLOR_PAGE_ADDR;

    for (uint32_t addr = NAMED_COLOR_PAGE_ADDR;
         addr + sizeof(named_color_snapshot_t) <= NAMED_COLOR_PAGE_END_ADDR;
         addr += sizeof(named_color_snapshot_t))
    {
        uint32_t magic = *(volatile uint32_t *)addr;
        if (slot_is_erased(magic))
        {
            bool whole_slot_erased = true;
            for (uint32_t offset = 0; offset < sizeof(named_color_snapshot_t); offset += sizeof(uint32_t))
            {
                if (!slot_is_erased(*(volatile uint32_t *)(addr + offset)))
                {
                    whole_slot_erased = false;
                    break;
                }
            }
            m_named_next_free_addr = whole_slot_erased ? addr : NAMED_COLOR_PAGE_END_ADDR;
            break;
        }

        named_color_snapshot_t candidate;
        memcpy(&candidate, (const void *)addr, sizeof(candidate));
        if (!named_color_snapshot_valid(&candidate))
        {
            NRF_LOG_WARNING("Invalid named color snapshot at 0x%X", addr);
            m_named_next_free_addr = NAMED_COLOR_PAGE_END_ADDR;
            break;
        }

        m_named_colors = candidate;
        m_named_next_free_addr = addr + sizeof(named_color_snapshot_t);
    }

    m_named_colors_loaded = true;
}

/* Записывает новый снимок списка во флеш-память и обновляет состояние только после успешной записи. */
static bool named_colors_save(void)
{
    named_color_snapshot_t snapshot = m_named_colors;
    snapshot.magic = NAMED_COLOR_RECORD_MAGIC;
    snapshot.generation++;
    snapshot.checksum = named_color_checksum(&snapshot);

    if (m_named_next_free_addr + sizeof(snapshot) > NAMED_COLOR_PAGE_END_ADDR)
    {
        nrfx_nvmc_page_erase(NAMED_COLOR_PAGE_ADDR);
        if (!wait_for_nvmc_ready())
        {
            NRF_LOG_ERROR("Named color storage erase timed out");
            m_named_next_free_addr = NAMED_COLOR_PAGE_END_ADDR;
            return false;
        }
        m_named_next_free_addr = NAMED_COLOR_PAGE_ADDR;
    }

    uint32_t words[sizeof(snapshot) / sizeof(uint32_t)];
    memcpy(words, &snapshot, sizeof(snapshot));

    for (uint32_t i = 1; i < (sizeof(snapshot) / sizeof(uint32_t)); i++)
    {
        uint32_t addr = m_named_next_free_addr + (i * sizeof(uint32_t));
        if (!nrfx_nvmc_word_writable_check(addr, words[i]))
        {
            NRF_LOG_ERROR("Named color storage slot is not writable at 0x%X", addr);
            m_named_next_free_addr = NAMED_COLOR_PAGE_END_ADDR;
            return false;
        }
        nrfx_nvmc_word_write(addr, words[i]);
        if (!wait_for_nvmc_ready())
        {
            NRF_LOG_ERROR("Named color storage write timed out at 0x%X", addr);
            m_named_next_free_addr = NAMED_COLOR_PAGE_END_ADDR;
            return false;
        }
    }

    uint32_t magic_addr = m_named_next_free_addr;
    if (!nrfx_nvmc_word_writable_check(magic_addr, words[0]))
    {
        NRF_LOG_ERROR("Named color storage commit word is not writable at 0x%X", magic_addr);
        m_named_next_free_addr = NAMED_COLOR_PAGE_END_ADDR;
        return false;
    }
    nrfx_nvmc_word_write(magic_addr, words[0]);
    if (!wait_for_nvmc_ready())
    {
        NRF_LOG_ERROR("Named color storage commit timed out at 0x%X", magic_addr);
        m_named_next_free_addr = NAMED_COLOR_PAGE_END_ADDR;
        return false;
    }

    m_named_colors = snapshot;
    m_named_next_free_addr += sizeof(snapshot);
    return true;
}

/* Ищет именованный цвет и копирует его в выходной параметр; используется командой apply_color. */
bool color_storage_named_get(const char *name, hsv_t *p_hsv)
{
    if (!named_color_name_valid(name) || p_hsv == NULL) return false;

    named_colors_load();
    for (uint32_t i = 0; i < m_named_colors.count; i++)
    {
        if (strcmp(m_named_colors.colors[i].name, name) == 0)
        {
            *p_hsv = m_named_colors.colors[i].color;
            return true;
        }
    }

    return false;
}

/* Добавляет именованный цвет или обновляет существующий; вызывается командами добавления в USB CLI. */
bool color_storage_named_set(const char *name, hsv_t hsv)
{
    if (!named_color_name_valid(name)) return false;

    named_colors_load();
    named_color_snapshot_t previous = m_named_colors;
    uint32_t index = 0;
    while (index < m_named_colors.count &&
           strcmp(m_named_colors.colors[index].name, name) != 0)
    {
        index++;
    }

    if (index == m_named_colors.count)
    {
        if (m_named_colors.count >= COLOR_STORAGE_NAMED_COLOR_MAX) return false;
        m_named_colors.count++;
    }

    memset(&m_named_colors.colors[index], 0, sizeof(m_named_colors.colors[index]));
    memcpy(m_named_colors.colors[index].name, name, strlen(name));
    m_named_colors.colors[index].color = hsv;

    if (!named_colors_save())
    {
        m_named_colors = previous;
        return false;
    }

    return true;
}

/* Удаляет цвет по имени и сохраняет обновленный список; вызывается командой del_color. */
bool color_storage_named_delete(const char *name)
{
    if (!named_color_name_valid(name)) return false;

    named_colors_load();
    uint32_t index = 0;
    while (index < m_named_colors.count &&
           strcmp(m_named_colors.colors[index].name, name) != 0)
    {
        index++;
    }
    if (index == m_named_colors.count) return false;

    named_color_snapshot_t previous = m_named_colors;
    for (uint32_t i = index; i + 1U < m_named_colors.count; i++)
    {
        m_named_colors.colors[i] = m_named_colors.colors[i + 1U];
    }
    m_named_colors.count--;
    memset(&m_named_colors.colors[m_named_colors.count], 0, sizeof(m_named_colors.colors[m_named_colors.count]));

    if (!named_colors_save())
    {
        m_named_colors = previous;
        return false;
    }

    return true;
}

/* Возвращает число сохраненных именованных цветов; используется USB CLI при выводе списка. */
uint32_t color_storage_named_count(void)
{
    named_colors_load();
    return m_named_colors.count;
}

/* Копирует цвет по индексу в выходную структуру; используется для построчного вывода USB CLI. */
bool color_storage_named_get_at(uint32_t index, color_storage_named_color_t *p_color)
{
    if (p_color == NULL) return false;

    named_colors_load();
    if (index >= m_named_colors.count) return false;

    *p_color = m_named_colors.colors[index];
    return true;
}
