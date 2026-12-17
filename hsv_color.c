#include "hsv_color.h"
#include <math.h>

/* Преобразует HSV в RGB; используется драйвером светодиода перед настройкой PWM-каналов. */
rgb_t hsv_to_rgb(uint16_t h, uint8_t s, uint8_t v)
{
    rgb_t rgb;

    if (h >= HUE_MAX)
    {
        h = (uint16_t)(h % HUE_MAX);
    }

    float sf = s / 100.0f;
    float vf = v / 100.0f;

    float c = vf * sf;
    float x = c * (1.0f - fabsf(fmodf(h / 60.0f, 2.0f) - 1.0f));
    float m = vf - c;

    float r1, g1, b1;

    if (h < 60)
    {
        r1 = c; g1 = x; b1 = 0;
    }
    else if (h < 120)
    {
        r1 = x; g1 = c; b1 = 0;
    }
    else if (h < 180)
    {
        r1 = 0; g1 = c; b1 = x;
    }
    else if (h < 240)
    {
        r1 = 0; g1 = x; b1 = c;
    }
    else if (h < 300)
    {
        r1 = x; g1 = 0; b1 = c;
    }
    else
    {
        r1 = c; g1 = 0; b1 = x;
    }

    rgb.r = (uint8_t)((r1 + m) * 255.0f + 0.5f);
    rgb.g = (uint8_t)((g1 + m) * 255.0f + 0.5f);
    rgb.b = (uint8_t)((b1 + m) * 255.0f + 0.5f);

    return rgb;
}

/* Преобразует RGB в HSV; используется USB CLI при задании цвета в RGB-формате. */
hsv_t rgb_to_hsv(uint8_t r, uint8_t g, uint8_t b)
{
    hsv_t hsv;
    float rf = r / 255.0f;
    float gf = g / 255.0f;
    float bf = b / 255.0f;

    float max = rf > gf ? (rf > bf ? rf : bf) : (gf > bf ? gf : bf);
    float min = rf < gf ? (rf < bf ? rf : bf) : (gf < bf ? gf : bf);
    float delta = max - min;

    /* Value */
    hsv.value = (uint8_t)(max * 100.0f + 0.5f);

    /* Saturation */
    if (max <= 0.0f)
    {
        hsv.saturation = 0;
    }
    else
    {
        hsv.saturation = (uint8_t)((delta / max) * 100.0f + 0.5f);
    }

    /* Hue */
    float hue = 0.0f;
    if (delta > 0.0f)
    {
        if (max == rf)
        {
            hue = 60.0f * fmodf((gf - bf) / delta, 6.0f);
        }
        else if (max == gf)
        {
            hue = 60.0f * (((bf - rf) / delta) + 2.0f);
        }
        else
        {
            hue = 60.0f * (((rf - gf) / delta) + 4.0f);
        }
        if (hue < 0.0f)
        {
            hue += 360.0f;
        }
    }

    uint16_t h16 = (uint16_t)(hue + 0.5f);
    if (h16 >= HUE_MAX)
    {
        h16 = (uint16_t)(h16 % HUE_MAX);
    }
    hsv.hue = h16;

    return hsv;
}