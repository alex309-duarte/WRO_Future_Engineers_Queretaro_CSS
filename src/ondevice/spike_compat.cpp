// spike_compat implementation: the LEGO SPIKE Prime API of design v6
// (heading PD on the gyro, timed turns, encoder-measured advances) rebuilt on
// top of hiwonder::Brick, so the Open Challenge and Obstacle Challenge
// mission code runs unchanged on the Hiwonder board. Steering goes to the
// HX-12H bus servo, drive to motor M4 (closed-loop speed or firmware position
// control), heading comes from the yaw integrated by the Brick.

#include "spike_compat/spike_compat.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>

/* Lidar scan (Oradar_S2L.cpp): 360 distances in mm, one per degree (index 0
   = right, 90 = rear, 180 = left, 270 = front); 0 means no reading. The scan
   counter increases with every full scan (0 = no lidar data yet). */
void Oradar_S2L_Get_Buffer(float *buffer);
unsigned long Oradar_S2L_Get_Scan_Seq(void);

namespace {

/* --- Background log of IMU, lidar and control commands -------------------
   One CSV per run: /home/maker/spike_log_<date>_<time>.csv
   (WRO_SPIKE_LOG=<path> changes the path, WRO_SPIKE_LOG=0 turns it off).
   A low-priority thread (nice 19) writes one "imu" row per new IMU sample
   (20 Hz): the whole IMU sample, the lidar distances front/right/back/left
   and the last steering and drive commands, so the heading corrections can
   be checked afterwards. Event rows (start/end of turns and advances, with
   the reason they ended, and gyro resets) carry their values in ev_a..ev_c.
   The control loops only store their commands in atomics and queue events:
   they never touch the file or wait for the thread. The file is flushed
   every 0.5 s, so an emergency stop (_exit) loses at most half a second. */
namespace registro {

std::atomic<const char *> ultima_accion{"idle"};  // last command started
std::atomic<double> direccion{0.0};    // last normalized steering command
std::atomic<double> motor_rps{0.0};    // last drive command, r/s (limit in position moves)

struct Evento {
    std::chrono::steady_clock::time_point t;
    const char *nombre;   // string literal
    double a, b, c;
};
std::mutex mutex_eventos;
std::vector<Evento> eventos;   // filled by the control thread, emptied by the log thread

hiwonder::Brick *brick = nullptr;
FILE *archivo = nullptr;
std::thread hilo;
std::atomic<bool> parar{false};
const auto t0 = std::chrono::steady_clock::now();

double segundos(std::chrono::steady_clock::time_point t) {
    return std::chrono::duration<double>(t - t0).count();
}

/* Queues an event row; drops it if the log is off or the queue is full. */
void evento(const char *nombre, double a = NAN, double b = NAN, double c = NAN) {
    if (archivo == nullptr) return;
    std::lock_guard<std::mutex> lock(mutex_eventos);
    if (eventos.size() < 256) {
        eventos.push_back({std::chrono::steady_clock::now(), nombre, a, b, c});
    }
}

void escribir_eventos(std::vector<Evento> &pendientes) {
    {
        std::lock_guard<std::mutex> lock(mutex_eventos);
        pendientes.swap(eventos);
    }
    for (const auto &e : pendientes) {
        std::fprintf(archivo, "%.3f,%s,,,,,,,,,,,,,,,,,,,%g,%g,%g\n",
                     segundos(e.t), e.nombre, e.a, e.b, e.c);
    }
    pendientes.clear();
}

void bucle() {
    setpriority(PRIO_PROCESS, static_cast<id_t>(syscall(SYS_gettid)), 19);
    std::vector<Evento> pendientes;
    float scan[360];
    auto ultimo_flush = std::chrono::steady_clock::now();
    while (!parar.load()) {
        brick->wait_for_imu(std::chrono::milliseconds(200));
        const hiwonder::ImuSample s = brick->imu();
        Oradar_S2L_Get_Buffer(scan);
        const unsigned long scan_lidar = Oradar_S2L_Get_Scan_Seq();
        const auto ahora = std::chrono::steady_clock::now();
        escribir_eventos(pendientes);
        std::fprintf(archivo,
                     "%.3f,imu,%s,%.2f,%.2f,%.2f,%.2f,%.3f,%.3f,%.3f,%.1f,%.1f,%llu,"
                     "%.0f,%.0f,%.0f,%.0f,%lu,%.3f,%.3f,,,\n",
                     segundos(ahora), ultima_accion.load(), s.yaw_deg,
                     s.gyro_z_dps, s.gyro_x_dps, s.gyro_y_dps,
                     s.accel_x_g, s.accel_y_g, s.accel_z_g, s.roll_deg, s.pitch_deg,
                     static_cast<unsigned long long>(s.sequence),
                     scan[270], scan[0], scan[90], scan[180], scan_lidar,
                     direccion.load(), motor_rps.load());
        if (ahora - ultimo_flush >= std::chrono::milliseconds(500)) {
            std::fflush(archivo);
            ultimo_flush = ahora;
        }
    }
    escribir_eventos(pendientes);
    std::fflush(archivo);
}

/* Stops the thread and closes the file. Called from Spike_Detach and at
   exit, before the Brick is destroyed. */
void detener() noexcept {
    if (!hilo.joinable()) return;
    parar = true;
    try {
        hilo.join();
    } catch (...) {
        return;
    }
    std::fclose(archivo);
    archivo = nullptr;
    brick = nullptr;
}

void iniciar(hiwonder::Brick *b) {
    if (hilo.joinable() && brick == b) return;   // already logging this board
    detener();
    if (b == nullptr) return;
    const char *env = std::getenv("WRO_SPIKE_LOG");
    if (env != nullptr && std::string(env) == "0") return;
    std::string ruta;
    if (env != nullptr && *env != '\0') {
        ruta = env;
    } else {
        char nombre[64];
        const std::time_t ahora = std::time(nullptr);
        std::strftime(nombre, sizeof(nombre), "spike_log_%Y%m%d_%H%M%S.csv",
                      std::localtime(&ahora));
        ruta = std::string("/home/maker/") + nombre;
    }
    archivo = std::fopen(ruta.c_str(), "w");
    if (archivo == nullptr) {
        std::printf("Warning: could not create the IMU/lidar log %s\n", ruta.c_str());
        return;
    }
    std::fprintf(archivo,
                 "t_s,type,last_cmd,yaw_deg,gyro_z_dps,gyro_x_dps,gyro_y_dps,"
                 "accel_x_g,accel_y_g,accel_z_g,roll_deg,pitch_deg,imu_seq,"
                 "front_mm,right_mm,back_mm,left_mm,lidar_scan,steering,drive_rps,"
                 "ev_a,ev_b,ev_c\n");
    std::printf("IMU/lidar log: %s\n", ruta.c_str());
    static bool atexit_registrado = false;
    if (!atexit_registrado) {
        /* Registered after the Brick was created, so it runs before the
           Brick is destroyed at exit. */
        atexit_registrado = true;
        std::atexit([] { detener(); });
    }
    brick = b;
    parar = false;
    hilo = std::thread(bucle);
}

}  // namespace registro
}  // namespace

namespace spike_compat {
namespace detail {

// Global state of the layer (the original API is a set of free C functions,
// so the binding is global). Set by Spike_Attach().
hiwonder::Brick *g_brick = nullptr;
Config g_config{};
bool g_attached = false;

/* PD state, equivalent to the "global error" of the hub script. */
double g_prev_error = 0.0;

/* Gains copied verbatim from references/hailo10h_spike/spike.cpp (hub
   functions da / apd / ag). The error is in decidegrees (see
   to_decidegrees). */
constexpr double kForwardKp = 0.05;   // da(): Spike_Forward
constexpr double kForwardKd = 0.0;
constexpr double kFollowKp  = 0.08;   // apd(): Spike_Follow_Reference
constexpr double kFollowKd  = 0.7;
constexpr double kAdvanceKp = 0.02;   // ag(): Spike_Advance_For_Degrees
constexpr double kAdvanceKd = 0.05;

// Returns the bound Brick; throws std::logic_error if Spike_Attach() was not
// called.

hiwonder::Brick &brick() {
    if (!g_attached || g_brick == nullptr) {
        throw std::logic_error(
            "spike_compat: call Spike_Attach() before using the API");
    }
    return *g_brick;
}

// Guards that refuse to move with uncalibrated (zero) scale factors.
void require_steering_calibration() {
    if (g_config.pd_output_to_steering == 0.0) {
        throw std::logic_error(
            "spike_compat: pd_output_to_steering not calibrated; the LEGO factor 6.4 "
            "does not carry over to the HX-12H Ackermann linkage");
    }
}

void require_speed_calibration() {
    if (g_config.rps_at_speed_100 <= 0.0) {
        throw std::logic_error("spike_compat: rps_at_speed_100 not calibrated");
    }
}

double clamp_unit(double v) { return std::max(-1.0, std::min(1.0, v)); }

/* SPIKE speed (signed, 0..100) -> rev/s, clamped to the hard safety limit. */
float speed_to_rps(int speed) {
    require_speed_calibration();
    const double rps =
        (static_cast<double>(speed) / 100.0) * g_config.rps_at_speed_100;
    const double limit = static_cast<double>(g_config.max_rps_limit);
    return static_cast<float>(std::max(-limit, std::min(limit, rps)));
}

/* The hub yaw came in tenths of a degree and the PD was tuned in those
   units. The scale is kept so the original gains mean the same: the error
   enters the PD in decidegrees. */
double to_decidegrees(double degrees) { return degrees * 10.0; }

/* One step of the original PD:  error = s1 - s2;  et = kp*error + kd*(error - ea).
   Applies steering and, if requested, drive speed. Returns the error and
   stores it, as "global error" did on the hub. output_sign = -1 in reverse:
   the steering acts on the heading the opposite way when the robot drives
   backwards. Side effects: moves the steering servo (and the drive motor if
   drive_motor is true). */
double pd_step(double s1, double s2, int speed, double kp, double kd,
               bool drive_motor, double deadband = 0.0, double output_sign = 1.0) {
    /* Validate the whole calibration BEFORE touching hardware: otherwise the
       steering would move and only then fail on the speed check, leaving the
       robot half-actuated. */
    require_steering_calibration();
    if (drive_motor) require_speed_calibration();
    const double error = spike_compat::apply_deadband(s1 - s2, deadband);
    const double et = (kp * error) + (kd * (error - g_prev_error));
    g_prev_error = error;

    // PD output -> normalized steering, clamped to the calibrated limits.
    const double direccion = clamp_unit(output_sign * et * g_config.pd_output_to_steering);
    brick().set_steering(direccion, g_config.steering);
    registro::direccion = direccion;
    if (drive_motor) {
        brick().set_motor_speed(brick().position_motor_id(),
                                speed_to_rps(speed));
        registro::motor_rps = speed_to_rps(speed);
    }
    return error;
}

/* Next loop step: waits for a NEW IMU sample (20 Hz). With a fixed period
   the PD sometimes saw the same yaw twice (D = 0) and other times a double
   step (D x2). If the IMU does not arrive, it blocks no longer than 5
   periods. */
void wait_control_step() {
    brick().wait_for_imu(g_config.control_period * 5);
}

/* Heading dead band in PD units (decidegrees). */
double heading_deadband() { return g_config.heading_deadband_deg * 10.0; }

}  // namespace detail

double apply_deadband(double error, double band) {
    if (!(band > 0.0)) return error;
    if (std::fabs(error) <= band) return 0.0;
    return error > 0.0 ? error - band : error + band;
}

// A null brick_ptr leaves the layer unattached.
void Spike_Attach(hiwonder::Brick *brick_ptr, const Config &config) {
    detail::g_brick = brick_ptr;
    detail::g_config = config;
    detail::g_prev_error = 0.0;
    detail::g_attached = (brick_ptr != nullptr);
    registro::iniciar(brick_ptr);
}

void Spike_Detach() noexcept {
    registro::detener();
    detail::g_brick = nullptr;
    detail::g_attached = false;
    detail::g_prev_error = 0.0;
}

bool Spike_Is_Attached() noexcept { return detail::g_attached; }

const Config &Spike_Get_Config() { return detail::g_config; }

void Spike_Update_Config(const Config &config) {
    detail::g_config = config;
    detail::g_prev_error = 0.0;
}

// Steering only: normalized = tire_turn * scale * direction, clamped to -1..1.
void Steer_Tire_Turn(int direction, int tire_turn) {
    auto &b = detail::brick();
    if (detail::g_config.tire_turn_to_steering == 0.0) {
        throw std::logic_error(
            "spike_compat: tire_turn_to_steering not calibrated");
    }
    const double direccion = detail::clamp_unit(static_cast<double>(tire_turn) *
                                                detail::g_config.tire_turn_to_steering *
                                                static_cast<double>(direction));
    b.set_steering(direccion, detail::g_config.steering);
    registro::direccion = direccion;
}

/* Original ag()/ag_u(): reset the relative position of motor B, drove it at
   a constant duty cycle (with the sign of speed) and looped until |degrees|
   was reached, correcting the heading with the PD; then COAST.

   Here the distance is controlled by the STM32 position loop (MOVE_RELATIVE,
   validated on the bench 2026-08-22), and the host only corrects the
   heading. It is more accurate than the original, but it DIFFERS: no speed
   command is sent to the drive (position motor, M4) during the advance,
   because set_motor_speed would cancel the position move in the firmware.
   "speed" becomes the speed limit; its sign, the direction of travel (the
   firmware only accepts a positive limit, the direction goes in the ticks).
   Blocks until the move ends, `stop` fires or position_timeout_ms expires;
   always finishes with the motors in COAST. */
bool Advance_For_Degrees_Until(int speed, int degrees, int reference,
                               const std::function<bool()> &stop) {
    auto &b = detail::brick();
    detail::require_steering_calibration();
    detail::require_speed_calibration();
    const bool reversa = speed < 0;   // reverse
    const double sentido = reversa ? -1.0 : 1.0;
    const auto ticks = static_cast<std::int32_t>(std::llround(
        sentido * std::fabs(static_cast<double>(degrees)) *
        detail::g_config.spike_degrees_to_ticks));
    const float max_rps = std::fabs(detail::speed_to_rps(speed));
    /* ag_u(): in reverse the steering acts the opposite way and with lower gain. */
    const double kp = reversa ? detail::kAdvanceKp * detail::g_config.reverse_kp_factor
                              : detail::kAdvanceKp;
    const double kd = reversa ? detail::kAdvanceKd * detail::g_config.reverse_kd_factor
                              : detail::kAdvanceKd;
    const double signo_salida = reversa ? -1.0 : 1.0;

    if (ticks == 0) {
        /* ag(speed, 0) on the hub did not move; the firmware rejects a delta
           of 0 ticks (this happens when the mission subtracts as much as it
           measures, e.g. hypotenuse - 400 = 0). */
        Spike_Coast_Motors();
        return false;
    }

    // Zero the encoder, then hand the distance to the firmware position loop.
    b.zero_motor_position();
    b.move_motor_relative(ticks, max_rps,
                          detail::g_config.position_tolerance_ticks,
                          detail::g_config.position_timeout_ms);
    registro::ultima_accion = "advance";
    registro::motor_rps = sentido * max_rps;
    registro::evento("advance_start", degrees, speed, reference);
    const char *fin = "advance_end_timeout";   // why the advance ended (log)

    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::milliseconds(detail::g_config.position_timeout_ms);
    bool detenido = false;   // true if `stop` ended the advance early
    // Heading-correction loop: one PD step (steering only) per IMU sample
    // until the firmware reports the move finished.
    for (;;) {
        if (stop && stop()) {
            b.cancel_motor_position();
            detenido = true;
            fin = "advance_end_stop";
            break;
        }
        detail::pd_step(detail::to_decidegrees(b.imu().yaw_deg),
                        detail::to_decidegrees(static_cast<double>(reference)),
                        speed, kp, kd, false, detail::heading_deadband(), signo_salida);
        const auto status = b.motor_position_status();
        if (status.valid && !status.active) {
            fin = "advance_end_done";
            break;
        }
        if (status.valid && detail::g_config.advance_finish_ticks > 0 &&
            std::abs(status.error_ticks) <= detail::g_config.advance_finish_ticks) {
            /* Already arrived except for the fine settling. If the
               cancellation is not confirmed, the stop below also cancels the
               move. */
            try {
                b.cancel_motor_position();
            } catch (const std::runtime_error &) {
            }
            fin = "advance_end_near";
            break;
        }
        if (std::chrono::steady_clock::now() > deadline) break;
        detail::wait_control_step();
    }
    Spike_Coast_Motors();
    registro::evento(fin, b.imu().yaw_deg);
    return detenido;
}

}  // namespace spike_compat

/* ------------------------------------------------------------------------ */
extern "C" {

namespace sd = spike_compat::detail;

/* --- REPL transport: obsolete ------------------------------------------ */

/* Kept for source compatibility: "opening the serial port" now opens the
   Hiwonder board. Returns 0 on success, -1 on error. */
int Spike_Serial_Init(void) {
    try {
        sd::brick().open();
        return 0;
    } catch (const std::exception &) {
        return -1;
    }
}

void Spike_Close_Serial(void) {
    if (spike_compat::Spike_Is_Attached()) {
        registro::detener();   // no more log rows once the board is closed
        sd::g_brick->close();
    }
}

/* REPL-only functions: no-ops. */
void Spike_Send_Serial_Data(char[]) {}
char *Spike_Read_Serial_Data(void) { static char empty[1] = ""; return empty; }
void Spike_Interpreter(void) {}
void Spike_Initialize_Libraries(void) {}
void Spike_End_Function(void) {}

/* Concatenates list_lenght C strings into buffer (with the final '\0').
   The caller provides a buffer large enough. */
void Spike_Concatenate(int list_lenght, const char *argument_1[], char *buffer) {
    int i = 0;
    for (int j = 0; j < list_lenght; ++j) {
        const char *current_string = argument_1[j];
        int k = 0;
        while (true) {
            buffer[i] = current_string[k];
            if (current_string[k] == '\0') break;
            ++k;
            ++i;
        }
    }
}

/* --- Steering and stop -------------------------------------------------- */

/* The original distinguished LONGEST_PATH and SHORTEST_PATH because motor F
   could make full revolutions. A bus servo with mechanical limits does not
   have that problem: both variants centre the same way. */
void Spike_Center_Vehicle(void) {
    sd::brick().center_steering(sd::g_config.steering);
    registro::direccion = 0.0;
}

void Spike_Center_Vehicle_Short(void) { Spike_Center_Vehicle(); }

/* All four motors stop and coast; the steering servo keeps its position. */
void Spike_Coast_Motors(void) {
    sd::brick().stop_all();
    registro::motor_rps = 0.0;
}

/* Original: motor.stop(port.F, stop=HOLD) and motor.stop(port.B, stop=HOLD).
   Here: firmware position HOLD (MOTOR_EXT v3) on the drive motor; the
   steering servo already holds its position by itself. If the firmware does
   not support HOLD (older than pos-v8), it falls back to a plain stop. */
void Spike_Hold_Motors(void) {
    auto &b = sd::brick();
    const auto &cfg = sd::g_config;
    try {
        const auto status = b.hold_motor_position(
            cfg.hold_max_rps, cfg.hold_tolerance_ticks, cfg.hold_max_pulse);
        registro::motor_rps = 0.0;
        if (status.state == hiwonder::MotorPositionState::holding) return;
    } catch (const std::runtime_error &) {
        /* no reply: fall back to the stop */
    }
    b.stop_all();
}

/* --- Gyro --------------------------------------------------------------- */

/* Sets the yaw and clears the PD memory so the next D term does not see a
   jump. */
void Spike_Reset_Gyro(float degrees) {
    registro::evento("reset_gyro", sd::brick().imu().yaw_deg, degrees);
    sd::brick().reset_yaw(static_cast<double>(degrees));
    sd::g_prev_error = 0.0;
}

float Spike_Get_Gyro(void) {
    return static_cast<float>(sd::brick().imu().yaw_deg);
}

/* --- Non-blocking loops: one PD step per call --------------------------- */

/* Heading hold: PD on yaw vs reference (deg, converted to decidegrees),
   steering and drive at `speed`. */
void Spike_Forward(int speed, int reference) {
    registro::ultima_accion = "forward";
    sd::pd_step(sd::to_decidegrees(sd::brick().imu().yaw_deg),
                sd::to_decidegrees(static_cast<double>(reference)),
                speed, sd::kForwardKp, sd::kForwardKd, true,
                sd::heading_deadband());
}

void Spike_Follow_Reference(int speed, float reference_1, float reference_2) {
    registro::ultima_accion = "follow";
    /* Here the references are user quantities (e.g. LiDAR distances), not
       angles: they are not converted to decidegrees. */
    sd::pd_step(static_cast<double>(reference_1),
                static_cast<double>(reference_2),
                speed, sd::kFollowKp, sd::kFollowKd, true);
}

/* --- Blocking ----------------------------------------------------------- */

/* See spike_compat::Advance_For_Degrees_Until: same advance, without a stop
   condition. */
void Spike_Advance_For_Degrees(int speed, int degrees, int reference) {
    spike_compat::Advance_For_Degrees_Until(speed, degrees, reference, {});
}

namespace {

/* Common body of turn / small_turn. The original repeated the duty cycle
   inside the loop; here the speed is closed-loop and setting it once is
   enough. A time guard (position_timeout_ms) is added that the original did
   NOT have: an endless loop with the motor running is a real risk on the
   bench. Steering is fixed at tire_turn for the whole turn; the end
   condition is on the yaw only. Blocks, then leaves the drive in HOLD.
   rear_stop_mm > 0 and speed < 0: also stops early once the rear lidar
   distance drops to rear_stop_mm or less. */
void turn_impl(int direction, int speed, float degrees, int tire_turn,
               bool small, int rear_stop_mm = 0) {
    auto &b = sd::brick();
    if (sd::g_config.tire_turn_to_steering == 0.0) {
        throw std::logic_error(
            "spike_compat: tire_turn_to_steering not calibrated");
    }
    sd::require_speed_calibration();  /* before moving the steering */
    spike_compat::Steer_Tire_Turn(direction, tire_turn);
    b.set_motor_speed(b.position_motor_id(), sd::speed_to_rps(speed));
    registro::ultima_accion = small ? "small_turn" : "turn";
    registro::motor_rps = sd::speed_to_rps(speed);
    registro::evento(small ? "small_turn_start" : "turn_start", degrees, speed, rear_stop_mm);
    const char *fin = "turn_end_timeout";   // why the turn ended (log)
    float atras = NAN;                      // last rear distance read, mm

    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::milliseconds(sd::g_config.position_timeout_ms);
    const bool vigilar_atras = speed < 0 && rear_stop_mm > 0;   // watch the rear
    for (;;) {
        if (vigilar_atras) {
            float scan[360];
            Oradar_S2L_Get_Buffer(scan);
            atras = scan[90];   // rear of the robot, mm
            if (atras > 0.0f && atras <= static_cast<float>(rear_stop_mm)) {
                fin = "turn_end_rear";
                break;
            }
        }
        const double yaw = b.imu().yaw_deg;
        // turn: until |yaw| reaches |degrees|.
        // small_turn: until direction * yaw drops to |degrees| (signed).
        const bool done = small
            ? !(std::fabs(static_cast<double>(degrees)) <
                static_cast<double>(direction) * yaw)
            : !(std::fabs(static_cast<double>(degrees)) > std::fabs(yaw));
        if (done) {
            fin = "turn_end_degrees";
            break;
        }
        if (std::chrono::steady_clock::now() > deadline) break;
        sd::wait_control_step();
    }
    Spike_Coast_Motors();
    registro::evento(fin, b.imu().yaw_deg, atras);
    //Spike_Hold_Motors();
}

}  // namespace

void Spike_Turn_For_Degrees(int direction, int speed, float degrees, int tire_turn,
                            int rear_distance_mm) {
    turn_impl(direction, speed, degrees, tire_turn, false, rear_distance_mm);
}

void Spike_Small_Turn(int direction, int speed, float degrees, int tire_turn) {
    turn_impl(direction, speed, degrees, tire_turn, true);
}

}  // extern "C"
