idf_component_register(
    SRCS "voice_ble.c"
    INCLUDE_DIRS "include"
    REQUIRES app_update bt nvs_flash board esp_timer
)

# The last three tap the HCI traffic between the controller and the NimBLE host (VoiceStick ADR-020).
target_link_options(${COMPONENT_LIB} INTERFACE
    "-Wl,--wrap=ble_hs_hci_util_set_data_len"
    "-Wl,--wrap=esp_vhci_host_register_callback"
    "-Wl,--wrap=ble_transport_to_hs_acl_impl"
    "-Wl,--wrap=ble_hci_trans_hs_acl_tx")
