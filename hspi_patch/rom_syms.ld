/*
 * ESP8266 Mask ROM (0x4000xxxx) and stock eagle_fw2.elf internal symbols
 * for standalone HSPI transport shim linking.
 */

INCLUDE "C:/msys64/opt/ESP8266_RTOS_SDK/components/esp8266/ld/esp8266.rom.ld"

/* Mask ROM runtime & printf/ISR/GPIO primitives */
PROVIDE(ets_intr_lock          = 0x40000f74);
PROVIDE(ets_intr_unlock        = 0x40000f80);
PROVIDE(ets_isr_attach         = 0x40000f88);
PROVIDE(ets_isr_mask           = 0x40000f98);
PROVIDE(ets_isr_unmask         = 0x40000fa8);
PROVIDE(ets_memset             = 0x400018a4);
PROVIDE(ets_memcpy             = 0x400018b4);
PROVIDE(ets_memmove            = 0x400018c4);
PROVIDE(ets_memcmp             = 0x400018d4);
PROVIDE(rom_memcpy             = 0x400018b4);
PROVIDE(rom_memset             = 0x400018a4);
PROVIDE(ets_install_putc1      = 0x4000242c);
PROVIDE(ets_printf             = 0x400024cc);
PROVIDE(ets_bzero              = 0x40002ae8);
PROVIDE(ets_delay_us           = 0x40002ecc);
PROVIDE(ets_update_cpu_frequency = 0x40002f04);
PROVIDE(multofup               = 0x400031c0);
PROVIDE(gpio_init              = 0x40004c50);
PROVIDE(gpio_output_set        = 0x40004cd0);
PROVIDE(gpio_input_get         = 0x40004cf0);
PROVIDE(gpio_pin_intr_state_set = 0x40004d90);
PROVIDE(gpio_intr_ack          = 0x40004dcc);

/* Mask ROM LLDESC / SIP / SLC helpers */
PROVIDE(lldesc_build_chain     = 0x40004f40);
PROVIDE(lldesc_num2link        = 0x40005050);
PROVIDE(lldesc_set_owner       = 0x4000507c);
PROVIDE(sip_alloc_to_host_evt  = 0x40005180);
PROVIDE(sip_reclaim_tx_data_pkt = 0x400052c0);
PROVIDE(sip_reclaim_from_host_cmd = 0x4000534c);
PROVIDE(sip_install_rx_ctrl_cb = 0x4000544c);
PROVIDE(sip_install_rx_data_cb = 0x4000545c);
PROVIDE(sip_post_init          = 0x400056c4);
PROVIDE(sip_send               = 0x40005808);
PROVIDE(sip_get_ptr            = 0x400058a8);
PROVIDE(slc_from_host_chain_recycle = 0x40005e94);
PROVIDE(slc_init_credit        = 0x4000608c);
PROVIDE(slc_add_credits        = 0x400060ac);

/* Stock eagle_fw2.elf internal touchpoint & helper symbols */
PROVIDE(fw2_slc_init           = 0x4010051c);
PROVIDE(fw2_slc_isr            = 0x401005e4);
PROVIDE(fw2_sip_tx_cb          = 0x40100988);
PROVIDE(fw2_sip_rx_frame       = 0x40100b38);
PROVIDE(fw2_sip_rx_ctrl_dispatch = 0x40100e10);
PROVIDE(fw2_pkt_desc_alloc     = 0x40106434);
PROVIDE(fw2_pkt_desc_free      = 0x40106554);
PROVIDE(fw2_mac_tx_enqueue     = 0x40109d44);
PROVIDE(fw2_slc_info_ptr       = 0x3ffe88a0);
