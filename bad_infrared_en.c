#include <furi.h>

#include <gui/gui.h>
#include <gui/view.h>
#include <gui/view_dispatcher.h>
#include <gui/modules/submenu.h>
#include <gui/elements.h>

#include <dialogs/dialogs.h>
#include <storage/storage.h>
#include <flipper_format/flipper_format.h>

#include <infrared.h>
#include <lib/infrared/worker/infrared_transmit.h>

#include <string.h>
#include <stdlib.h>
#include <ctype.h>
#include <stdint.h>
#include <stdio.h>

#define TAG "BadInfrared"

#define MAIN_VIEW_ID 0
#define PROGRESS_VIEW_ID 1

#define BACK_EVENT_ID 100
#define DOUBLE_BACK_MS 700

#define MAX_LINE_LENGTH 128
#define MAX_DELAY_MS 60000
#define COMMAND_DELAY_MS 150
#define MAX_RAW_TIMINGS 1024

typedef enum {
    TvPhilips = 0,
    TvSamsung,
    TvRoku,
} TvType;

typedef enum {
    ScriptReady,
    ScriptRunning,
    ScriptFinished,
    ScriptError,
    ScriptCancelled,
} ScriptState;

typedef struct {
    uint8_t progress;
    ScriptState state;
} ProgressModel;

typedef struct {
    Gui* gui;
    ViewDispatcher* dispatcher;
    Submenu* submenu;
    View* progress_view;

    DialogsApp* dialogs;
    Storage* storage;

    FuriString* selected_file;

    FuriThread* worker;
    FuriTimer* back_timer;

    TvType selected_tv;

    volatile bool cancel_requested;
    volatile bool script_running;

    uint32_t last_back_tick;
    uint8_t back_click_count;

    bool progress_screen_active;

} BadInfraredApp;


// ==================================================
// REMOTE CONTROL FILE PATHS
// ==================================================

static const char* get_remote_path(TvType tv) {
    switch(tv) {
    case TvPhilips:
        return APP_ASSETS_PATH("PhilipsTV.ir");

    case TvSamsung:
        return APP_ASSETS_PATH("Samsung.ir");

    case TvRoku:
        return APP_ASSETS_PATH("Roku.ir");

    default:
        return NULL;
    }
}

// ==================================================
// SCRIPT COMMAND MAPPING
// ==================================================

static const char* get_signal_name(
    TvType tv,
    const char* command) {

    if(strcmp(command, "UP") == 0)
        return "Up";

    if(strcmp(command, "DOWN") == 0)
        return "Down";

    if(strcmp(command, "LEFT") == 0)
        return "Left";

    if(strcmp(command, "RIGHT") == 0)
        return "Right";

    switch(tv) {

    case TvPhilips:

        if(strcmp(command, "OK") == 0)
            return "Ok";

        if(strcmp(command, "ON/OFF") == 0)
            return "On_off";

        if(strcmp(command, "V_UP") == 0)
            return "Vol_up";

        if(strcmp(command, "V_DN") == 0)
            return "Vol_dn";

        if(strcmp(command, "BT home") == 0)
            return "Home";

        break;

    case TvSamsung:

        if(strcmp(command, "OK") == 0)
            return "Select";

        if(strcmp(command, "ON/OFF") == 0)
            return "Power";

        if(strcmp(command, "V_UP") == 0)
            return "Vol_up";

        if(strcmp(command, "V_DN") == 0)
            return "Vol_dn";

        if(strcmp(command, "BT home") == 0)
            return "Smarthub";

        break;

    case TvRoku:

        if(strcmp(command, "OK") == 0)
            return "Ok";

        if(strcmp(command, "ON/OFF") == 0)
            return "POWER";

        if(strcmp(command, "V_UP") == 0)
            return "VOL+";

        if(strcmp(command, "V_DN") == 0)
            return "V_down";

        if(strcmp(command, "BT home") == 0)
            return "Home";

        break;
    }

    return NULL;
}


// ==================================================
// UPDATE SCRIPT PROGRESS
// ==================================================

static void update_progress(
    BadInfraredApp* app,
    uint8_t percent,
    ScriptState state) {

    if(percent > 100) {
        percent = 100;
    }

    with_view_model(
        app->progress_view,
        ProgressModel * model,
        {
            model->progress = percent;
            model->state = state;
        },
        true
    );
}


// ==================================================
// DRAW PROGRESS SCREEN
// ==================================================

static void progress_draw_callback(
    Canvas* canvas,
    void* model_ptr) {

    ProgressModel* model = model_ptr;

    canvas_clear(canvas);
    canvas_set_font(canvas, FontSecondary);

    switch(model->state) {

    case ScriptReady:

        canvas_draw_str(
            canvas, 5, 10,
            "Press OK to start"
        );

        canvas_draw_str(
            canvas, 5, 20,
            "Bad Infrared"
        );

        break;

    case ScriptRunning:

        canvas_draw_str(
            canvas, 5, 10,
            "Bad Infrared"
        );

        canvas_draw_str(
            canvas, 5, 20,
            "Running script..."
        );

        break;

    case ScriptFinished:

        canvas_draw_str(
            canvas, 5, 10,
            "Bad Infrared"
        );

        canvas_draw_str(
            canvas, 5, 20,
            "Script completed!"
        );

        break;

    case ScriptCancelled:

        canvas_draw_str(
            canvas, 5, 10,
            "Script cancelled"
        );

        break;

    case ScriptError:

        canvas_draw_str(
            canvas, 5, 10,
            "Script error!"
        );

        break;
    }

    // Draw progress bar
    elements_progress_bar(
        canvas,
        5,
        29,
        88,
        model->progress / 100.0f
    );

    // Display percentage
    char percent_text[8];

    snprintf(
        percent_text,
        sizeof(percent_text),
        "%u%%",
        (unsigned int)model->progress
    );

    canvas_draw_str(
        canvas,
        97,
        36,
        percent_text
    );

    // Display instructions
    if(model->state == ScriptRunning) {

        canvas_draw_str(
            canvas, 5, 45,
            "Please wait..."
        );

    } else {

        canvas_draw_str(
            canvas, 5, 45,
            "OK = Start"
        );
    }

    canvas_draw_str(
        canvas, 5, 54,
        "Back x2 = Main menu"
    );

    canvas_draw_str(
        canvas, 5, 63,
        "Back x3 = Exit app"
    );
}


// ==================================================
// STRING UTILITIES
// ==================================================

static char* trim_text(char* text) {

    while(isspace((unsigned char)*text)) {
        text++;
    }

    size_t length = strlen(text);

    while(length > 0 &&
          isspace((unsigned char)text[length - 1])) {

        text[--length] = '\0';
    }

    return text;
}


static uint32_t bytes_to_uint32(
    const uint8_t* bytes) {

    return
        ((uint32_t)bytes[0]) |
        ((uint32_t)bytes[1] << 8) |
        ((uint32_t)bytes[2] << 16) |
        ((uint32_t)bytes[3] << 24);
}


// ==================================================
// CANCELLABLE DELAY
// ==================================================

static bool script_delay(
    BadInfraredApp* app,
    uint32_t milliseconds) {

    while(milliseconds > 0) {

        if(app->cancel_requested) {
            return false;
        }

        uint32_t step =
            milliseconds > 25 ? 25 : milliseconds;

        furi_delay_ms(step);

        milliseconds -= step;
    }

    return !app->cancel_requested;
}


// ==================================================
// TRANSMIT PARSED INFRARED SIGNAL
// ==================================================

static bool send_parsed(FlipperFormat* remote) {

    bool success = false;

    FuriString* protocol_name =
        furi_string_alloc();

    uint8_t address_bytes[4] = {0};
    uint8_t command_bytes[4] = {0};

    do {

        if(!flipper_format_read_string(
               remote,
               "protocol",
               protocol_name)) {

            break;
        }

        InfraredProtocol protocol =
            infrared_get_protocol_by_name(
                furi_string_get_cstr(protocol_name)
            );

        if(protocol == InfraredProtocolUnknown) {
            break;
        }

        if(!flipper_format_read_hex(
               remote,
               "address",
               address_bytes,
               4)) {

            break;
        }

        if(!flipper_format_read_hex(
               remote,
               "command",
               command_bytes,
               4)) {

            break;
        }

        InfraredMessage message = {
            .protocol = protocol,
            .address = bytes_to_uint32(address_bytes),
            .command = bytes_to_uint32(command_bytes),
            .repeat = false,
        };

        infrared_send(&message, 1);

        success = true;

    } while(false);

    furi_string_free(protocol_name);

    return success;
}


// ==================================================
// TRANSMIT RAW INFRARED SIGNAL
// ==================================================

static bool send_raw(FlipperFormat* remote) {

    uint32_t frequency = 38000;
    float duty_cycle = 0.33f;
    uint32_t count = 0;

    if(!flipper_format_read_uint32(
           remote,
           "frequency",
           &frequency,
           1)) {

        return false;
    }

    if(!flipper_format_read_float(
           remote,
           "duty_cycle",
           &duty_cycle,
           1)) {

        return false;
    }

    if(!flipper_format_get_value_count(
           remote,
           "data",
           &count)) {

        return false;
    }

    if(count == 0 || count > MAX_RAW_TIMINGS) {
        return false;
    }

    if(frequency < 10000 || frequency > 1000000 ||
       duty_cycle <= 0.0f || duty_cycle > 1.0f) {

        return false;
    }

    uint32_t* timings =
        malloc(count * sizeof(uint32_t));

    if(!timings) {
        return false;
    }

    bool success =
        flipper_format_read_uint32(
            remote,
            "data",
            timings,
            count
        );

    if(success) {

        infrared_send_raw_ext(
            timings,
            count,
            true,
            frequency,
            duty_cycle
        );
    }

    free(timings);

    return success;
}


// ==================================================
// FIND AND TRANSMIT REMOTE BUTTON
// ==================================================

static bool send_signal(
    BadInfraredApp* app,
    FlipperFormat* remote,
    const char* signal_name) {

    if(app->cancel_requested) {
        return false;
    }

    if(!flipper_format_rewind(remote)) {
        return false;
    }

    FuriString* name = furi_string_alloc();
    FuriString* type = furi_string_alloc();

    bool found = false;
    bool success = false;

    while(flipper_format_read_string(
        remote,
        "name",
        name)) {

        if(strcmp(
               furi_string_get_cstr(name),
               signal_name) == 0) {

            found = true;
            break;
        }
    }

    if(found &&
       flipper_format_read_string(
           remote,
           "type",
           type)) {

        const char* signal_type =
            furi_string_get_cstr(type);

        if(strcmp(signal_type, "parsed") == 0) {

            success = send_parsed(remote);

        } else if(strcmp(signal_type, "raw") == 0) {

            success = send_raw(remote);
        }
    }

    if(!success) {

        FURI_LOG_E(
            TAG,
            "Failed to send signal: %s",
            signal_name
        );
    }

    furi_string_free(type);
    furi_string_free(name);

    return success;
}


// ==================================================
// EXECUTE SCRIPT COMMAND
// ==================================================

static bool execute_line(
    BadInfraredApp* app,
    FlipperFormat* remote,
    char* line) {

    char* command = trim_text(line);

    // Ignore empty lines and comments
    if(command[0] == '\0' ||
       command[0] == '#' ||
       command[0] == ';') {

        return true;
    }

    // DELAY command
    if(strncmp(command, "DELAY", 5) == 0 &&
       (command[5] == '\0' ||
        isspace((unsigned char)command[5]))) {

        char* value =
            trim_text(command + 5);

        if(*value == '\0' || *value == '-') {
            return false;
        }

        char* end = NULL;

        unsigned long delay_ms =
            strtoul(value, &end, 10);

        if(end == value ||
           *end != '\0' ||
           delay_ms > MAX_DELAY_MS) {

            return false;
        }

        return script_delay(
            app,
            (uint32_t)delay_ms
        );
    }

    const char* signal_name =
        get_signal_name(
            app->selected_tv,
            command
        );

    if(!signal_name) {

        FURI_LOG_E(
            TAG,
            "Invalid command: %s",
            command
        );

        return false;
    }

    if(!send_signal(
           app,
           remote,
           signal_name)) {

        return false;
    }

    return script_delay(
        app,
        COMMAND_DELAY_MS
    );
}


// ==================================================
// READ TXT FILE LINE
// ==================================================

static bool read_line(
    File* file,
    char* buffer,
    size_t capacity,
    bool* overflow) {

    size_t position = 0;
    bool received = false;

    *overflow = false;

    while(true) {

        char character;

        if(storage_file_read(
               file,
               &character,
               1) != 1) {

            break;
        }

        received = true;

        if(character == '\n') {
            break;
        }

        if(character == '\r') {
            continue;
        }

        if(position + 1 < capacity) {

            buffer[position++] = character;

        } else {

            *overflow = true;
        }
    }

    buffer[position] = '\0';

    return received;
}


// ==================================================
// EXECUTE SCRIPT FILE
// ==================================================

static bool execute_script(
    BadInfraredApp* app) {

    const char* remote_path =
        get_remote_path(app->selected_tv);

    if(!remote_path) {
        return false;
    }

    File* script =
        storage_file_alloc(app->storage);

    if(!storage_file_open(
           script,
           furi_string_get_cstr(app->selected_file),
           FSAM_READ,
           FSOM_OPEN_EXISTING)) {

        storage_file_free(script);
        return false;
    }

    uint64_t file_size =
        storage_file_size(script);

    FlipperFormat* remote =
        flipper_format_file_alloc(app->storage);

    if(!flipper_format_file_open_existing(
           remote,
           remote_path)) {

        flipper_format_free(remote);

        storage_file_close(script);
        storage_file_free(script);

        return false;
    }

    char line[MAX_LINE_LENGTH];

    bool overflow = false;
    bool success = true;

    uint32_t line_number = 0;

    while(!app->cancel_requested) {

        bool has_line = read_line(
            script,
            line,
            sizeof(line),
            &overflow
        );

        if(!has_line) {
            break;
        }

        line_number++;

        if(overflow ||
           !execute_line(app, remote, line)) {

            FURI_LOG_E(
                TAG,
                "Error on line %lu",
                (unsigned long)line_number
            );

            success = false;
            break;
        }

        uint64_t position =
            storage_file_tell(script);

        uint8_t percent = 100;

        if(file_size > 0) {

            percent = (uint8_t)(
                (position * 100ULL) / file_size
            );
        }

        update_progress(
            app,
            percent,
            ScriptRunning
        );
    }

    if(app->cancel_requested) {
        success = false;
    }

    flipper_format_file_close(remote);
    flipper_format_free(remote);

    storage_file_close(script);
    storage_file_free(script);

    return success;
}


// ==================================================
// SCRIPT EXECUTION THREAD
// ==================================================

static int32_t script_worker(void* context) {

    BadInfraredApp* app = context;

    bool success = execute_script(app);

    if(app->cancel_requested) {

        update_progress(
            app,
            0,
            ScriptCancelled
        );

    } else if(success) {

        update_progress(
            app,
            100,
            ScriptFinished
        );

    } else {

        update_progress(
            app,
            0,
            ScriptError
        );
    }

    app->script_running = false;

    return 0;
}


// ==================================================
// START SCRIPT EXECUTION
// ==================================================

static void start_script(
    BadInfraredApp* app) {

    if(app->script_running) {
        return;
    }

    if(app->worker) {

        furi_thread_join(app->worker);
        furi_thread_free(app->worker);

        app->worker = NULL;
    }

    app->cancel_requested = false;
    app->script_running = true;

    update_progress(
        app,
        0,
        ScriptRunning
    );

    app->worker = furi_thread_alloc_ex(
        "BadIRWorker",
        4096,
        script_worker,
        app
    );

    furi_thread_start(app->worker);
}


// ==================================================
// CANCEL SCRIPT AND RETURN TO MAIN MENU
// ==================================================

static void return_to_main_menu(
    BadInfraredApp* app) {

    app->cancel_requested = true;

    if(app->worker) {

        furi_thread_join(app->worker);
        furi_thread_free(app->worker);

        app->worker = NULL;
    }

    app->script_running = false;
    app->cancel_requested = false;

    app->progress_screen_active = false;

    update_progress(
        app,
        0,
        ScriptReady
    );

    view_dispatcher_switch_to_view(
        app->dispatcher,
        MAIN_VIEW_ID
    );
}


// ==================================================
// RESET BACK BUTTON CLICK COUNTER
// ==================================================

static void reset_back_clicks(
    BadInfraredApp* app) {

    furi_timer_stop(app->back_timer);

    app->back_click_count = 0;
    app->last_back_tick = 0;
}


// ==================================================
// REGISTER BACK BUTTON CLICKS
// ==================================================

static void register_back_click(
    BadInfraredApp* app) {

    uint32_t now = furi_get_tick();

    if(app->back_click_count == 0 ||
       (uint32_t)(now - app->last_back_tick) >
           furi_ms_to_ticks(DOUBLE_BACK_MS)) {

        app->back_click_count = 0;
    }

    app->last_back_tick = now;

    app->back_click_count++;

    // Triple press: exit application
    if(app->back_click_count >= 3) {

        reset_back_clicks(app);

        app->cancel_requested = true;

        view_dispatcher_stop(
            app->dispatcher
        );

        return;
    }

    // Wait for additional clicks
    furi_timer_stop(app->back_timer);

    furi_timer_start(
        app->back_timer,
        furi_ms_to_ticks(DOUBLE_BACK_MS)
    );
}


// ==================================================
// BACK BUTTON TIMER
// ==================================================

static void back_timer_callback(void* context) {

    BadInfraredApp* app = context;

    view_dispatcher_send_custom_event(
        app->dispatcher,
        BACK_EVENT_ID
    );
}


// ==================================================
// HANDLE BACK BUTTON EVENTS
// ==================================================

static bool custom_event_callback(
    void* context,
    uint32_t event) {

    BadInfraredApp* app = context;

    if(event != BACK_EVENT_ID) {
        return false;
    }

    uint8_t clicks = app->back_click_count;

    reset_back_clicks(app);

    if(clicks == 2 &&
       app->progress_screen_active) {

        return_to_main_menu(app);
    }

    return true;
}


// ==================================================
// PROGRESS SCREEN INPUT
// ==================================================

static bool progress_input_callback(
    InputEvent* event,
    void* context) {

    BadInfraredApp* app = context;

    if(event->key == InputKeyOk &&
       event->type == InputTypeShort) {

        reset_back_clicks(app);

        if(!app->script_running) {
            start_script(app);
        }

        return true;
    }

    // Let ViewDispatcher handle the Back button.
    return false;
}


// ==================================================
// NAVIGATION CALLBACK
// ==================================================

static bool navigation_callback(void* context) {

    BadInfraredApp* app = context;

    register_back_click(app);

    return true;
}


// ==================================================
// SELECT TV AND SCRIPT FILE
// ==================================================

static void select_callback(
    void* context,
    uint32_t index) {

    BadInfraredApp* app = context;

    reset_back_clicks(app);

    app->selected_tv = (TvType)index;

    DialogsFileBrowserOptions options;

    dialog_file_browser_set_basic_options(
        &options,
        ".txt",
        NULL
    );

    options.base_path = "/ext";
    options.hide_ext = false;

    FuriString* browser_path =
        furi_string_alloc_set("/ext");

    bool selected =
        dialog_file_browser_show(
            app->dialogs,
            app->selected_file,
            browser_path,
            &options
        );

    furi_string_free(browser_path);

    if(!selected) {
        return;
    }

    reset_back_clicks(app);

    app->progress_screen_active = true;

    update_progress(
        app,
        0,
        ScriptReady
    );

    view_dispatcher_switch_to_view(
        app->dispatcher,
        PROGRESS_VIEW_ID
    );
}


// ==================================================
// MAIN APPLICATION
// ==================================================

int32_t bad_infrared_app(void* p) {

    UNUSED(p);

    BadInfraredApp* app =
        malloc(sizeof(BadInfraredApp));

    app->cancel_requested = false;
    app->script_running = false;

    app->worker = NULL;

    app->last_back_tick = 0;
    app->back_click_count = 0;

    app->progress_screen_active = false;

    app->gui =
        furi_record_open(RECORD_GUI);

    app->dialogs =
        furi_record_open(RECORD_DIALOGS);

    app->storage =
        furi_record_open(RECORD_STORAGE);

    app->selected_file =
        furi_string_alloc();

    app->dispatcher =
        view_dispatcher_alloc();

    app->submenu =
        submenu_alloc();

    app->progress_view =
        view_alloc();

    // Create Back button timer
    app->back_timer = furi_timer_alloc(
        back_timer_callback,
        FuriTimerTypeOnce,
        app
    );

    // Configure progress screen
    view_allocate_model(
        app->progress_view,
        ViewModelTypeLocking,
        sizeof(ProgressModel)
    );

    view_set_context(
        app->progress_view,
        app
    );

    view_set_draw_callback(
        app->progress_view,
        progress_draw_callback
    );

    view_set_input_callback(
        app->progress_view,
        progress_input_callback
    );

    // Main menu
    submenu_set_header(
        app->submenu,
        "Choose your TV"
    );

    submenu_add_item(
        app->submenu,
        "Philips",
        TvPhilips,
        select_callback,
        app
    );

    submenu_add_item(
        app->submenu,
        "Samsung",
        TvSamsung,
        select_callback,
        app
    );

    submenu_add_item(
        app->submenu,
        "Roku",
        TvRoku,
        select_callback,
        app
    );

    // Configure events
    view_dispatcher_set_event_callback_context(
        app->dispatcher,
        app
    );

    view_dispatcher_set_navigation_event_callback(
        app->dispatcher,
        navigation_callback
    );

    view_dispatcher_set_custom_event_callback(
        app->dispatcher,
        custom_event_callback
    );

    // Register screens
    view_dispatcher_add_view(
        app->dispatcher,
        MAIN_VIEW_ID,
        submenu_get_view(app->submenu)
    );

    view_dispatcher_add_view(
        app->dispatcher,
        PROGRESS_VIEW_ID,
        app->progress_view
    );

    // Attach GUI
    view_dispatcher_attach_to_gui(
        app->dispatcher,
        app->gui,
        ViewDispatcherTypeFullscreen
    );

    update_progress(
        app,
        0,
        ScriptReady
    );

    view_dispatcher_switch_to_view(
        app->dispatcher,
        MAIN_VIEW_ID
    );

    // Run application
    view_dispatcher_run(app->dispatcher);

    // Cancel running script before cleanup
    app->cancel_requested = true;

    if(app->worker) {

        furi_thread_join(app->worker);
        furi_thread_free(app->worker);

        app->worker = NULL;
    }

    // Free timer
    furi_timer_stop(app->back_timer);
    furi_timer_free(app->back_timer);

    // Remove screens
    view_dispatcher_remove_view(
        app->dispatcher,
        MAIN_VIEW_ID
    );

    view_dispatcher_remove_view(
        app->dispatcher,
        PROGRESS_VIEW_ID
    );

    submenu_free(app->submenu);
    view_free(app->progress_view);
    view_dispatcher_free(app->dispatcher);

    furi_string_free(app->selected_file);

    // Close services
    furi_record_close(RECORD_STORAGE);
    furi_record_close(RECORD_DIALOGS);
    furi_record_close(RECORD_GUI);

    free(app);

    return 0;
}
