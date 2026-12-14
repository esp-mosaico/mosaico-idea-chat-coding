set(trial_src)
if(CONFIG_LLM_TRIAL_ENABLE)
    set(trial_src "mosaico_trial.c")
endif()
idf_component_register(SRCS ${trial_src} INCLUDE_DIRS "include"
    PRIV_REQUIRES esp_app_format esp_http_client esp-tls esp_security efuse
                  esp_hw_support esp_timer mbedtls cjson claw_utils)
