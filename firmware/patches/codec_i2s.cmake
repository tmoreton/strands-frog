# esp_codec_dev 1.5.11 already supports the BSP's shared full-duplex data interface.
# Keep that pairing behavior and stop unused companion clocks after each close.
# Generate a build-local source so managed dependency files remain pristine.
include_guard(GLOBAL)

function(strands_patch_codec_i2s)
    idf_component_get_property(codec_target espressif__esp_codec_dev COMPONENT_LIB)
    idf_component_get_property(codec_dir espressif__esp_codec_dev COMPONENT_DIR)
    if(NOT TARGET "${codec_target}")
        message(FATAL_ERROR "Call strands_patch_codec_i2s() after esp_codec_dev is registered.")
    endif()
    get_target_property(already_patched "${codec_target}" STRANDS_I2S_PATCHED)
    if(already_patched)
        return()
    endif()

    set(manifest "${codec_dir}/idf_component.yml")
    set(original "${codec_dir}/platform/audio_codec_data_i2s.c")
    file(STRINGS "${manifest}" version REGEX "^version:")
    if(NOT version STREQUAL "version: 1.5.11")
        message(FATAL_ERROR "Strands Frog's audio clock fix requires esp_codec_dev 1.5.11. Review patches/codec_i2s.cmake before changing this dependency.")
    endif()
    file(SHA256 "${original}" source_hash)
    if(NOT source_hash STREQUAL "b30d62d4e3e4a2dbfcdb95c6b137109f88997a19281236c6f8fe16a8f52dc9d7")
        message(FATAL_ERROR "Unsupported esp_codec_dev I2S source. Restore pristine esp_codec_dev 1.5.11 before applying patches/codec_i2s.cmake.")
    endif()
    file(READ "${original}" source)

    # Idempotent changes also handle the lanes enabled eagerly by the board BSP.
    set(old_driver [=[    int ret;
    if (enable) {
        ret = i2s_channel_enable(channel);
    } else {
        ret = i2s_channel_disable(channel);
    }
    return ret == ESP_OK ? ESP_CODEC_DEV_OK : ESP_CODEC_DEV_DRV_ERR;]=])
    set(new_driver [=[    i2s_chan_info_t info = {0};
    if (i2s_channel_get_info(channel, &info) != ESP_OK) {
        return ESP_CODEC_DEV_DRV_ERR;
    }
    if (info.is_enabled == enable) {
        return ESP_CODEC_DEV_OK;
    }
    int ret;
    if (enable) {
        ret = i2s_channel_enable(channel);
    } else {
        ret = i2s_channel_disable(channel);
    }
    return ret == ESP_OK ? ESP_CODEC_DEV_OK : ESP_CODEC_DEV_DRV_ERR;]=])
    string(REPLACE "${old_driver}" "${new_driver}" patched "${source}")
    if(patched STREQUAL source)
        message(FATAL_ERROR "Couldn't apply the esp_codec_dev idempotent I2S clock fix.")
    endif()
    set(source "${patched}")

    # RX format setup starts TX as its master clock without marking playback active.
    # Stop that TX clock when RX closes, while retaining a genuinely active peer.
    set(old_companions [=[                if (playback == false && paired && paired->out_disable_pending)  {
                    ret = _i2s_drv_enable(paired, true, enable);
                    paired->out_disable_pending = false;
                }
                if (playback == true && paired && paired->in_disable_pending)  {
                    ret = _i2s_drv_enable(paired, false, enable);
                    paired->in_disable_pending = false;
                }]=])
    set(new_companions [=[                if (playback == false && paired && paired->out_handle &&
                    (paired->out_disable_pending || paired->out_enable == false)) {
                    ret = _i2s_drv_enable(paired, true, enable);
                    paired->out_disable_pending = false;
                }
                if (playback == true && paired && paired->in_handle &&
                    (paired->in_disable_pending || paired->in_enable == false)) {
                    ret = _i2s_drv_enable(paired, false, enable);
                    paired->in_disable_pending = false;
                }]=])
    string(REPLACE "${old_companions}" "${new_companions}" patched "${source}")
    if(patched STREQUAL source)
        message(FATAL_ERROR "Couldn't apply the esp_codec_dev companion I2S clock fix.")
    endif()

    set(generated "${CMAKE_BINARY_DIR}/strands_patches/audio_codec_data_i2s.c")
    file(MAKE_DIRECTORY "${CMAKE_BINARY_DIR}/strands_patches")
    set(previous "")
    if(EXISTS "${generated}")
        file(READ "${generated}" previous)
    endif()
    if(NOT previous STREQUAL patched)
        file(WRITE "${generated}" "${patched}")
    endif()

    get_target_property(codec_sources "${codec_target}" SOURCES)
    set(updated_sources)
    set(replaced_count 0)
    foreach(source_file IN LISTS codec_sources)
        get_filename_component(absolute_source "${source_file}" ABSOLUTE BASE_DIR "${codec_dir}")
        if(absolute_source STREQUAL original)
            list(APPEND updated_sources "${generated}")
            math(EXPR replaced_count "${replaced_count} + 1")
        else()
            list(APPEND updated_sources "${source_file}")
        endif()
    endforeach()
    if(NOT replaced_count EQUAL 1)
        message(FATAL_ERROR "Expected exactly one esp_codec_dev I2S source, found ${replaced_count}.")
    endif()
    set_property(TARGET "${codec_target}" PROPERTY SOURCES "${updated_sources}")
    set_property(TARGET "${codec_target}" PROPERTY STRANDS_I2S_PATCHED TRUE)
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${manifest}" "${original}")
    message(STATUS "Strands Frog audio clock fix enabled for esp_codec_dev 1.5.11")
endfunction()
