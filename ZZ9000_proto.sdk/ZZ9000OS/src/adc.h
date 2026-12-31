
int xadc_init();
/* Seeds the random source (random_source.h) from the noise of the temperature
 * channel in about 42 ms. Call it once at boot, after xadc_init. */
void xadc_seed_random_source(void);
float xadc_get_temperature();
float xadc_get_aux_voltage();
float xadc_get_int_voltage();
