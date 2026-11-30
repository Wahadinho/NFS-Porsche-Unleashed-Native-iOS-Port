volatile float stat_cpu = -1, stat_gpu = -1, stat_ram_mb = -1;
volatile float stat_game_w = -1, stat_sys_w = -1;
volatile float stat_cpu_c = -1, stat_gpu_c = -1;
void stats_start(void) {}
void stats_set_game_power(float w) { (void)w; }
