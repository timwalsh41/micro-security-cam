#ifndef INI_PARSER_H
#define INI_PARSER_H

#include <cstdint>
#include <cstddef>

/**
 * @brief Enum for SD logging enable modes.
 */
enum class SdEnabledMode : uint8_t
{
    TRUE,           // Always enabled
    FALSE,          // Completely disabled
    AFTER_SET_TIME  // Enabled only after set_time command
};

/**
 * @brief Enum for automatic NTP time synchronization modes.
 */
enum class NtpMode : uint8_t
{
    OFF,        // Never auto-syncs (default; preserves manual set_time workflow)
    STARTUP,    // Auto-syncs once after boot, then stops
    CONTINUOUS  // Auto-syncs and re-syncs on the SNTP cadence
};

/**
 * @file ini_parser.h
 * @brief INI-style configuration file parser and data structures.
 *
 * Provides a stateless, dependency-free parser for INI-format configuration
 * files. Supports sections, key-value pairs, comments, and whitespace
 * trimming.
 *
 * Example config file:
 * @code
 *   [wifi]
 *   ssid=MyNetwork
 *   password=MyPassword
 *
 *   [camera]
 *   resolution=VGA
 * @endcode
 *
 * Unknown keys and sections are silently ignored. Missing keys retain
 * their default values. Malformed lines are skipped gracefully.
 * Parsing never fails fatally — at worst, defaults are returned.
 */

/**
 * @brief Maximum length of a string field (including null terminator).
 */
static constexpr size_t CONFIG_FIELD_MAX_LENGTH = 64;

/**
 * @brief Parsed configuration data with typed sub-structs for each section.
 *
 * All string fields are fixed-size char arrays with null terminators.
 * Default values are safe for production use without any config file.
 */
struct ConfigData
{
    /**
     * @brief WiFi station mode configuration.
     */
    struct WifiConfig
    {
        char ssid[CONFIG_FIELD_MAX_LENGTH]{};
        char password[CONFIG_FIELD_MAX_LENGTH]{};
        char static_ip[CONFIG_FIELD_MAX_LENGTH]{};
        char gateway[CONFIG_FIELD_MAX_LENGTH]{};
        char subnet_mask[CONFIG_FIELD_MAX_LENGTH]{};
    };

    /**
     * @brief WiFi access point fallback configuration.
     */
    struct ApConfig
    {
        /** Compiled-in default AP SSID so the camera is reachable
         *  without any configuration (streaming-only default). */
        char ssid[CONFIG_FIELD_MAX_LENGTH]{"MicroCam"};
        char password[CONFIG_FIELD_MAX_LENGTH]{};
        char ap_ip[CONFIG_FIELD_MAX_LENGTH]{};
        char ap_gateway[CONFIG_FIELD_MAX_LENGTH]{};
        char ap_subnet_mask[CONFIG_FIELD_MAX_LENGTH]{};
    };

    /**
     * @brief Web server configuration.
     */
    struct WebConfig
    {
        uint16_t port{80};
        char password[CONFIG_FIELD_MAX_LENGTH]{};
        uint8_t max_streams{4};
    };

    /**
     * @brief Camera capture configuration.
     */
    struct CameraConfig
    {
        char resolution[CONFIG_FIELD_MAX_LENGTH]{"VGA"};
        uint8_t jpeg_quality{10};
        uint8_t grab_mode{0xFF};
        uint16_t rotation{0};
    };

    /**
     * @brief Video recording configuration.
     *
     * Resolution is stored as a string (e.g. "VGA", "HD") to keep
     * ConfigData platform-independent. The camera mapping layer
     * translates the string to a hal::FrameSize and pixel dimensions
     * at runtime.
     */
    struct VideoConfig
    {
        uint16_t fps{10};
        char resolution[CONFIG_FIELD_MAX_LENGTH]{"VGA"};
        uint16_t clip_duration_s{60};
        uint16_t max_file_size_mb{0};
        uint8_t jpeg_quality{10};
        bool audio_enabled{false};
        uint8_t mic_gain{2};
    };

    WifiConfig wifi;
    ApConfig ap;
    WebConfig web;
    CameraConfig camera;
    VideoConfig video;

    /**
     * @brief Logging configuration.
     */
    struct LoggingConfig
    {
        SdEnabledMode sd_enabled{SdEnabledMode::AFTER_SET_TIME};
        bool serial_enabled{true};
        char serial_min_level[CONFIG_FIELD_MAX_LENGTH]{"info"};
        char sd_min_level[CONFIG_FIELD_MAX_LENGTH]{"info"};
        uint8_t sd_retention_days{7};
    };

    LoggingConfig logging;

    /**
     * @brief Network time synchronization configuration.
     */
    struct TimeConfig
    {
        NtpMode ntp_mode{NtpMode::OFF};
        char ntp_server[CONFIG_FIELD_MAX_LENGTH]{"pool.ntp.org"};
    };

    TimeConfig time;
};

/**
 * @class IniParser
 * @brief Stateless utility for parsing INI-format configuration data.
 *
 * All methods are static — no instance state is needed. The parser
 * operates on a raw buffer (no file I/O) and returns a populated
 * ConfigData struct with defaults for any missing values.
 */
class IniParser
{
    public:
        /**
         * @brief Returns a ConfigData pre-populated with the compiled-in
         *         default configuration: WiFi settings blank, AP SSID
         *         `MicroCam` (open network), web port 80 with no password,
         *         and the camera/video defaults documented in the README
         *         configuration section.
         *
         * @return ConfigData with all default values.
         */
        static ConfigData defaults();

        /**
         * @brief Parses an INI-format buffer into a ConfigData struct.
         *
         * Missing keys retain their defaults. Unknown sections and keys
         * are silently skipped. Malformed lines (no '=') are ignored.
         *
         * @param content Pointer to the INI file content.
         * @param length  Number of bytes in the content buffer.
         * @return Populated ConfigData with parsed values and defaults.
         */
        static ConfigData parse(const char* content, size_t length);

    /**
     * @brief Parses an INI-format buffer and overlays it onto a base config.
     *
     * Starts from @p base and applies each recognized key=value line
     * setting-by-setting, so settings absent from the buffer retain
     * their values from @p base while settings present in the buffer
     * override @p base (including explicitly blanked values).
     *
     * @param base    Configuration providing values for settings the
     *                buffer does not mention.
     * @param content Pointer to the INI-format content.
     * @param length  Number of bytes in the content buffer.
     * @return Copy of @p base with recognized settings from the buffer
     *         applied on top.
     */
    static ConfigData overlay(const ConfigData& base,
                              const char* content, size_t length);

        /**
         * @brief Serializes a ConfigData struct into INI-format text.
         *
         * Writes a complete INI file representation to the provided buffer.
         * The output is round-trip compatible with parse() — serializing
         * a ConfigData and re-parsing it yields identical values.
         *
         * All fields are always written, including empty strings.
         * The output is null-terminated.
         *
         * @param data        The ConfigData to serialize.
         * @param buffer      Destination buffer for the INI text.
         * @param buffer_size Size of the destination buffer in bytes.
         * @return Number of bytes written (excluding null terminator).
         *         If buffer is null or too small, returns the number of
         *         bytes that would have been written.
         */
        static size_t serialize(const ConfigData& data,
                                char* buffer,
                                size_t buffer_size);

    private:
        // Maximum line length supported by the parser (excluding null terminator)
        static constexpr size_t MAX_LINE_LENGTH = 128;

        /**
         * @brief Parses an INI-format buffer starting from a given config.
         *
         * Shared implementation of parse() and overlay(): @p base is
         * taken by value as the starting config and each recognized
         * key=value line is applied on top of it.
         *
         * @param base    Starting configuration.
         * @param content Pointer to the INI-format content.
         * @param length  Number of bytes in the content buffer.
         * @return The resulting config.
         */
        static ConfigData parse_into(ConfigData base,
                                     const char* content, size_t length);

        /**
         * @brief Compares a parsed key against an expected name, case-insensitive.
         *
         * @param key_start Pointer to the start of the parsed key.
         * @param key_len   Length of the parsed key.
         * @param name      Expected key name (null-terminated).
         * @return true if the key matches, false otherwise.
         */
        static bool key_match(const char* key_start, size_t key_len, const char* name);

        /**
         * @brief Copies a raw value into a fixed-size buffer with null termination.
         *
         * @param val_start Pointer to the start of the value.
         * @param val_len   Length of the value.
         * @param buf       Destination buffer.
         * @param buf_size  Size of the destination buffer.
         */
        static void value_copy(const char* val_start, size_t val_len, char* buf, size_t buf_size);

        /**
         * @brief Extracts a string value into a fixed-size char array.
         *
         * @param val_start Pointer to the start of the value.
         * @param val_len   Length of the value.
         * @param dest      Destination char array.
         * @param dest_size Size of the destination char array.
         */
        static void get_string_val(const char* val_start, size_t val_len, char* dest, size_t dest_size);

        /**
         * @brief Parses a value as an unsigned integer.
         *
         * @param val_start Pointer to the start of the value.
         * @param val_len   Length of the value.
         * @param valid     Optional pointer to a bool set to true if parsing succeeded.
         * @param base      Numeric base for parsing (default 10).
         * @return Parsed unsigned integer value.
         */
        static uint32_t get_uint_val(const char* val_start, size_t val_len, bool* valid = nullptr, int base = 10);

        /**
         * @brief Parses a value as a boolean.
         *
         * Accepts "true" (case-insensitive) as true, anything else as false.
         *
         * @param val_start Pointer to the start of the value.
         * @param val_len   Length of the value.
         * @return true if the value matches "true", false otherwise.
         */
        static bool get_bool_val(const char* val_start, size_t val_len);

        /**
         * @brief Parses a value as an SdEnabledMode.
         *
         * Accepts "true", "false", "after_set_time" (case-insensitive).
         * Defaults to AFTER_SET_TIME on unrecognized value.
         *
         * @param val_start Pointer to the start of the value.
         * @param val_len   Length of the value.
         * @return Parsed SdEnabledMode value.
         */
        static SdEnabledMode get_sd_enabled_val(const char* val_start, size_t val_len);

        /**
         * @brief Parses a value as an NtpMode.
         *
         * Accepts "off", "startup", "continuous" (case-insensitive).
         * Defaults to OFF on unrecognized value.
         *
         * @param val_start Pointer to the start of the value.
         * @param val_len   Length of the value.
         * @return Parsed NtpMode value.
         */
        static NtpMode get_ntp_mode_val(const char* val_start, size_t val_len);
};

#endif // INI_PARSER_H
