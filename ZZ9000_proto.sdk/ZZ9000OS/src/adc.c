#include <stdio.h>
#include "xadcps.h"
#include "xtime_l.h"
#include "adc.h"
#include "random_source.h"

// XADC adc converter instance
XAdcPs Xadc;
static int temperature_ready;

int xadc_init() {
	printf("[adc] xadc_init()...\n");
	XAdcPs_Config* cfg;
	cfg = XAdcPs_LookupConfig(XPAR_XADCPS_0_DEVICE_ID);
	XAdcPs_CfgInitialize(&Xadc, cfg, cfg->BaseAddress);
	int status = XAdcPs_SelfTest(&Xadc);
	temperature_ready = status == XST_SUCCESS;
	printf("[adc] xadc_init() done: %d\n", status);
	return status;
}

/* A conversion takes about 3 us. Reading every 10 us never sees one twice. */
#define NOISE_PERIOD_TICKS (COUNTS_PER_SECOND / 100000U)
#define NOISE_DISCARD 16U

static XTime noise_next;

static uint16_t noise_sample(void)
{
	XTime now;

	do
		XTime_GetTime(&now);
	while (now < noise_next);
	noise_next = now + NOISE_PERIOD_TICKS;
	return XAdcPs_GetAdcData(&Xadc, XADCPS_CH_TEMP);
}

void xadc_seed_random_source(void)
{
	XTime boot_time;
	uint32_t i;
	int ready = 0;

	/* The default mode averages 16 conversions, which hides the noise. */
	XAdcPs_SetSequencerMode(&Xadc, XADCPS_SEQ_MODE_SAFE);
	XAdcPs_SetAvg(&Xadc, XADCPS_AVG_0_SAMPLES);
	XAdcPs_SetSequencerMode(&Xadc, XADCPS_SEQ_MODE_SINGCHAN);
	if (XAdcPs_SetSingleChParams(&Xadc, XADCPS_CH_TEMP, FALSE, FALSE,
	                             FALSE) == XST_SUCCESS) {
		XTime_GetTime(&noise_next);
		for (i = 0; i < NOISE_DISCARD; i++)
			(void)noise_sample();
		XTime_GetTime(&boot_time);
		ready = random_source_seed(noise_sample, &boot_time,
		                           sizeof(boot_time));
	}
	/* XAdcPs_Reset leaves the mode as it is, and the temperature register
	 * would then stop: write the default mode back. */
	XAdcPs_SetSequencerMode(&Xadc, XADCPS_SEQ_MODE_SAFE);
	printf("[random] %s\n", ready ? "seeded from XADC noise" :
	       "unavailable: XADC noise failed its checks");
}

float xadc_get_temperature() {
	/* Code zero converts to -273.15 C, outside the sensor range. */
	u16 raw = temperature_ready ? XAdcPs_GetAdcData(&Xadc, XADCPS_CH_TEMP) : 0;
	return XAdcPs_RawToTemperature(raw);
}

float xadc_get_aux_voltage() {
	u16 raw = XAdcPs_GetAdcData(&Xadc, XADCPS_CH_VCCAUX);
	return XAdcPs_RawToVoltage(raw);
}

float xadc_get_int_voltage() {
	u16 raw = XAdcPs_GetAdcData(&Xadc, XADCPS_CH_VCCINT);
	return XAdcPs_RawToVoltage(raw);
}
