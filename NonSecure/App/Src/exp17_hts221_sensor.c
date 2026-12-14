#include "u585_board.h"
#include "u585_demo.h"
#include "u585_i2c2.h"
#include "u585_log.h"

#include <stdio.h>

/* HTS221 7-bit address on B-U585I-IOT02A */
#ifndef U585_HTS221_ADDR7
#define U585_HTS221_ADDR7 0x5FU
#endif

#define HTS221_WHO_AM_I_REG 0x0FU
#define HTS221_WHO_AM_I_VAL 0xBCU
#define HTS221_CTRL_REG1    0x20U
#define HTS221_STATUS_REG   0x27U
#define HTS221_HUMIDITY_OUT_L 0x28U
#define HTS221_TEMP_OUT_L     0x2AU
#define HTS221_CALIB_FIRST    0x30U
#define HTS221_CALIB_LENGTH   16U

typedef struct
{
  uint16_t h0_rh_x2;
  uint16_t h1_rh_x2;
  uint16_t t0_degc_x8;
  uint16_t t1_degc_x8;
  int32_t h0_out;
  int32_t h1_out;
  int32_t t0_out;
  int32_t t1_out;
} U585_Hts221Calibration;

typedef struct
{
  uint32_t magic;
  uint32_t iterations;
  uint32_t tick_ms;
  uint32_t i2c_ready;
  uint32_t who_am_i;
  uint32_t who_ok;
  uint32_t calib_read_ok;
  uint32_t calib_ready;
  uint32_t ctrl_write_ok;
  uint32_t ctrl_read_ok;
  uint32_t ctrl_reg1;
  uint32_t status;
  uint32_t raw_temp;
  uint32_t raw_hum;
  int32_t raw_temp_s16;
  int32_t raw_hum_s16;
  int32_t temp_c_x100;
  int32_t humidity_rh_x100;
} U585_Exp17State;

volatile U585_Exp17State g_u585_exp17_state;
static U585_Hts221Calibration g_u585_hts221_calib;

static HAL_StatusTypeDef hts221_read(uint8_t reg, uint8_t *data, uint16_t len)
{
  return HAL_I2C_Mem_Read(&hi2c2_ns,
                          (uint16_t)(U585_HTS221_ADDR7 << 1),
                          reg,
                          I2C_MEMADD_SIZE_8BIT,
                          data,
                          len,
                          50);
}

static HAL_StatusTypeDef hts221_write(uint8_t reg, uint8_t value)
{
  return HAL_I2C_Mem_Write(&hi2c2_ns,
                           (uint16_t)(U585_HTS221_ADDR7 << 1),
                           reg,
                           I2C_MEMADD_SIZE_8BIT,
                           &value,
                           1,
                           50);
}

static int32_t hts221_decode_s16(uint8_t lo, uint8_t hi)
{
  uint16_t bits = (uint16_t)lo | ((uint16_t)hi << 8);
  return ((bits & 0x8000U) != 0U) ? (int32_t)bits - 65536 : (int32_t)bits;
}

static int32_t hts221_div_round(int64_t numerator, int64_t denominator)
{
  if (denominator < 0)
  {
    numerator = -numerator;
    denominator = -denominator;
  }

  if (numerator >= 0)
  {
    return (int32_t)((numerator + (denominator / 2)) / denominator);
  }

  return -(int32_t)(((-numerator) + (denominator / 2)) / denominator);
}

/* Return relative humidity in 0.01 %RH units, without clipping to 0..100. */
static int32_t hts221_humidity_x100(const U585_Hts221Calibration *calib,
                                    int32_t raw_hum)
{
  int64_t denominator = (int64_t)calib->h1_out - calib->h0_out;
  int64_t numerator =
      (int64_t)calib->h0_rh_x2 * 50 * denominator +
      (int64_t)(raw_hum - calib->h0_out) *
          ((int64_t)calib->h1_rh_x2 - calib->h0_rh_x2) * 50;

  return hts221_div_round(numerator, denominator);
}

/* Return temperature in 0.01 degC units. */
static int32_t hts221_temperature_x100(const U585_Hts221Calibration *calib,
                                       int32_t raw_temp)
{
  int64_t out_denominator = (int64_t)calib->t1_out - calib->t0_out;
  int64_t numerator =
      (int64_t)calib->t0_degc_x8 * 100 * out_denominator +
      (int64_t)(raw_temp - calib->t0_out) *
          ((int64_t)calib->t1_degc_x8 - calib->t0_degc_x8) * 100;

  return hts221_div_round(numerator, 8 * out_denominator);
}

static HAL_StatusTypeDef hts221_calibration_read(void)
{
  uint8_t data[HTS221_CALIB_LENGTH];
  HAL_StatusTypeDef status = hts221_read((uint8_t)(HTS221_CALIB_FIRST | 0x80U),
                                         data, HTS221_CALIB_LENGTH);

  if (status != HAL_OK)
  {
    return status;
  }

  g_u585_hts221_calib.h0_rh_x2 = data[0];
  g_u585_hts221_calib.h1_rh_x2 = data[1];
  g_u585_hts221_calib.t0_degc_x8 =
      (uint16_t)data[2] | ((uint16_t)(data[5] & 0x03U) << 8);
  g_u585_hts221_calib.t1_degc_x8 =
      (uint16_t)data[3] | ((uint16_t)((data[5] >> 2) & 0x03U) << 8);
  g_u585_hts221_calib.h0_out = hts221_decode_s16(data[6], data[7]);
  g_u585_hts221_calib.h1_out = hts221_decode_s16(data[10], data[11]);
  g_u585_hts221_calib.t0_out = hts221_decode_s16(data[12], data[13]);
  g_u585_hts221_calib.t1_out = hts221_decode_s16(data[14], data[15]);

  return HAL_OK;
}

static void exp17_log_i32(const char *prefix, int32_t value)
{
  char line[96];
  int written = snprintf(line, sizeof(line), "%s%ld", prefix, (long)value);

  if ((written > 0) && (written < (int)sizeof(line)))
  {
    U585_Log_WriteLine(line);
  }
}

static void exp17_log_x100(const char *prefix, int32_t value)
{
  char line[96];
  uint32_t magnitude = (value < 0) ? (uint32_t)(-(int64_t)value) : (uint32_t)value;
  int written = snprintf(line, sizeof(line), "%s%s%lu.%02lu",
                         prefix, (value < 0) ? "-" : "",
                         (unsigned long)(magnitude / 100U),
                         (unsigned long)(magnitude % 100U));

  if ((written > 0) && (written < (int)sizeof(line)))
  {
    U585_Log_WriteLine(line);
  }
}

static void exp17_log_x1000(const char *prefix, int32_t value)
{
  char line[96];
  uint32_t magnitude = (value < 0) ? (uint32_t)(-(int64_t)value) : (uint32_t)value;
  int written = snprintf(line, sizeof(line), "%s%s%lu.%03lu",
                         prefix, (value < 0) ? "-" : "",
                         (unsigned long)(magnitude / 1000U),
                         (unsigned long)(magnitude % 1000U));

  if ((written > 0) && (written < (int)sizeof(line)))
  {
    U585_Log_WriteLine(line);
  }
}

static void exp17_log_calibration(void)
{
  exp17_log_x100("[U585][17] H0_RH=", (int32_t)g_u585_hts221_calib.h0_rh_x2 * 50);
  exp17_log_x100("[U585][17] H1_RH=", (int32_t)g_u585_hts221_calib.h1_rh_x2 * 50);
  exp17_log_i32("[U585][17] H0_OUT=", g_u585_hts221_calib.h0_out);
  exp17_log_i32("[U585][17] H1_OUT=", g_u585_hts221_calib.h1_out);
  exp17_log_x1000("[U585][17] T0_DEGC=", (int32_t)g_u585_hts221_calib.t0_degc_x8 * 125);
  exp17_log_x1000("[U585][17] T1_DEGC=", (int32_t)g_u585_hts221_calib.t1_degc_x8 * 125);
  exp17_log_i32("[U585][17] T0_OUT=", g_u585_hts221_calib.t0_out);
  exp17_log_i32("[U585][17] T1_OUT=", g_u585_hts221_calib.t1_out);
}

static void exp17_init(void)
{
  uint8_t who = 0U;
  uint8_t ctrl_reg1 = 0U;

  U585_Board_InitBasicGpio();
  g_u585_exp17_state.magic = 0xA5850011UL;
  g_u585_exp17_state.iterations = 0U;
  g_u585_exp17_state.tick_ms = HAL_GetTick();
  g_u585_exp17_state.who_am_i = 0U;
  g_u585_exp17_state.who_ok = 0U;
  g_u585_exp17_state.calib_read_ok = 0U;
  g_u585_exp17_state.calib_ready = 0U;
  g_u585_exp17_state.ctrl_write_ok = 0U;
  g_u585_exp17_state.ctrl_read_ok = 0U;
  g_u585_exp17_state.ctrl_reg1 = 0U;
  g_u585_exp17_state.status = 0U;
  g_u585_exp17_state.raw_temp = 0U;
  g_u585_exp17_state.raw_hum = 0U;
  g_u585_exp17_state.raw_temp_s16 = 0;
  g_u585_exp17_state.raw_hum_s16 = 0;
  g_u585_exp17_state.temp_c_x100 = 0;
  g_u585_exp17_state.humidity_rh_x100 = 0;
  g_u585_exp17_state.i2c_ready = (U585_I2C2_Init() == HAL_OK) ? 1U : 0U;

  U585_Log_WriteLine("");
  U585_Log_WriteLine("[U585][17] HTS221 humidity/temp with factory calibration");
  U585_Log_WriteU32("[U585][17] i2c_ready=", g_u585_exp17_state.i2c_ready);

  if (g_u585_exp17_state.i2c_ready != 0U)
  {
    if (hts221_read(HTS221_WHO_AM_I_REG, &who, 1) == HAL_OK)
    {
      g_u585_exp17_state.who_am_i = who;
      g_u585_exp17_state.who_ok = (who == HTS221_WHO_AM_I_VAL) ? 1U : 0U;
    }
    U585_Log_WriteU32("[U585][17] WHO_AM_I=", g_u585_exp17_state.who_am_i);
    U585_Log_WriteU32("[U585][17] who_ok=", g_u585_exp17_state.who_ok);

    if (g_u585_exp17_state.who_ok != 0U)
    {
      g_u585_exp17_state.calib_read_ok =
          (hts221_calibration_read() == HAL_OK) ? 1U : 0U;
      g_u585_exp17_state.calib_ready =
          ((g_u585_exp17_state.calib_read_ok != 0U) &&
           (g_u585_hts221_calib.h1_out != g_u585_hts221_calib.h0_out) &&
           (g_u585_hts221_calib.t1_out != g_u585_hts221_calib.t0_out)) ? 1U : 0U;
      U585_Log_WriteU32("[U585][17] calib_read_ok=", g_u585_exp17_state.calib_read_ok);
      U585_Log_WriteU32("[U585][17] calib_ready=", g_u585_exp17_state.calib_ready);
      if (g_u585_exp17_state.calib_read_ok != 0U)
      {
        exp17_log_calibration();
      }

      /* PD=1, BDU=1, ODR=1 Hz */
      g_u585_exp17_state.ctrl_write_ok =
          (hts221_write(HTS221_CTRL_REG1, 0x85U) == HAL_OK) ? 1U : 0U;
      if (hts221_read(HTS221_CTRL_REG1, &ctrl_reg1, 1) == HAL_OK)
      {
        g_u585_exp17_state.ctrl_read_ok = 1U;
        g_u585_exp17_state.ctrl_reg1 = ctrl_reg1;
      }
      U585_Log_WriteU32("[U585][17] ctrl_write_ok=", g_u585_exp17_state.ctrl_write_ok);
      U585_Log_WriteU32("[U585][17] ctrl_read_ok=", g_u585_exp17_state.ctrl_read_ok);
      U585_Log_WriteU32("[U585][17] ctrl_reg1=", g_u585_exp17_state.ctrl_reg1);
    }
  }
}

static void exp17_loop(void)
{
  uint8_t status = 0U;
  uint8_t raw[4] = {0};

  g_u585_exp17_state.iterations++;
  g_u585_exp17_state.tick_ms = HAL_GetTick();

  if ((g_u585_exp17_state.i2c_ready != 0U) && (g_u585_exp17_state.who_ok != 0U))
  {
    if (hts221_read(HTS221_STATUS_REG, &status, 1) == HAL_OK)
    {
      g_u585_exp17_state.status = status;
      if ((status & 0x03U) == 0x03U)
      {
        /* auto-increment bit for multi-byte read */
        if (hts221_read((uint8_t)(HTS221_HUMIDITY_OUT_L | 0x80U), raw, 4) == HAL_OK)
        {
          g_u585_exp17_state.raw_hum =
              (uint32_t)raw[0] | ((uint32_t)raw[1] << 8);
          g_u585_exp17_state.raw_temp =
              (uint32_t)raw[2] | ((uint32_t)raw[3] << 8);
          g_u585_exp17_state.raw_hum_s16 = hts221_decode_s16(raw[0], raw[1]);
          g_u585_exp17_state.raw_temp_s16 = hts221_decode_s16(raw[2], raw[3]);

          U585_Log_WriteU32("[U585][17] time_ms=", g_u585_exp17_state.tick_ms);
          U585_Log_WriteU32("[U585][17] raw_hum=", g_u585_exp17_state.raw_hum);
          U585_Log_WriteU32("[U585][17] raw_temp=", g_u585_exp17_state.raw_temp);
          exp17_log_i32("[U585][17] raw_hum_s16=", g_u585_exp17_state.raw_hum_s16);
          exp17_log_i32("[U585][17] raw_temp_s16=", g_u585_exp17_state.raw_temp_s16);

          if (g_u585_exp17_state.calib_ready != 0U)
          {
            g_u585_exp17_state.humidity_rh_x100 =
                hts221_humidity_x100(&g_u585_hts221_calib,
                                     g_u585_exp17_state.raw_hum_s16);
            g_u585_exp17_state.temp_c_x100 =
                hts221_temperature_x100(&g_u585_hts221_calib,
                                        g_u585_exp17_state.raw_temp_s16);
            exp17_log_x100("[U585][17] humidity_rh=",
                           g_u585_exp17_state.humidity_rh_x100);
            exp17_log_x100("[U585][17] temp_c=",
                           g_u585_exp17_state.temp_c_x100);
          }
        }
      }
    }
  }

  U585_Board_ToggleGreenLed();
  HAL_Delay(1000U);
}

const U585_Demo U585_Demo_Exp17 = {
  "17",
  "HTS221 humidity and temperature sensor",
  exp17_init,
  exp17_loop,
};
