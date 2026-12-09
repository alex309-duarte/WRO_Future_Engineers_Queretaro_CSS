// WRO 2026 Future Engineers - Open Challenge program, design v7 (team CSS).
// Runs on the Raspberry Pi 5: waits for the start button (GPIO4), detects the
// driving direction with the RPLidar S2L, then drives 3 laps (12 corners)
// following the walls with the gyro of the Hiwonder board, re-aligning the
// heading on the wall after every turn, and stops in the starting section.
// Speeds are set in one place below; the turns use the turning model of the
// car (turn_model.h, from the calibration drives) to release the steering at
// the right heading for the speed and the side of the turn.
// Optional "Lidar Coordinates" window (lidar_display) for debugging over VNC.
 #include "spike.h"
#include "rasp_gpio.h"
#include "common_var.h"
#include "hiwonder_config.h"
#include "turn_model.h"
#include <math.h>

#include "Oradar_S2L.h"
#include "lidar_display.h"
#include "parada_emergencia.h"
#include <chrono>
#include <cstring>
#include <csignal>

void signal_handler(int signum);

pthread_t writer;  // lidar writer thread (Oradar_S2L_Lidar_Writer_Thread)

// Turn direction argument of Spike_Turn_For_Degrees: right / left.
int der = 1;
int izq = -1;

static float lidar_shared_buffer[360]; // local copy of the lidar buffer (mm per degree)

// Debounce: a reading is accepted only when 3 consecutive samples differ
// from each other by less than 3 cm.
#define LIDAR_DEBOUNCE_SAMPLES 3
#define LIDAR_DEBOUNCE_TOLERANCE_MM 30.0f // 3 cm

// Returns the distance (mm) at buffer index angle_index (Oradar layout,
// e.g. 270 = front) once LIDAR_DEBOUNCE_SAMPLES consecutive copies of the
// buffer agree within LIDAR_DEBOUNCE_TOLERANCE_MM. Blocks until they do.
static float Lidar_Debounced_Read(int angle_index){
    float samples[LIDAR_DEBOUNCE_SAMPLES];
    int count = 0;

    while(count < LIDAR_DEBOUNCE_SAMPLES){
        Oradar_S2L_Get_Buffer(&lidar_shared_buffer[0]);
        float value = lidar_shared_buffer[angle_index];

        if(count == 0 || fabsf(value - samples[count - 1]) <= LIDAR_DEBOUNCE_TOLERANCE_MM){
            samples[count] = value;
            count++;
        } else {
            samples[0] = value;
            count = 1;
        }
    }

    return samples[LIDAR_DEBOUNCE_SAMPLES - 1];
}

// --- Speeds (%; 100 = 5.7 wheel rev/s = 0.81 m/s over the ground) ------------
// FAST_MODE switches between the two speed sets:
//   1 = fast version (8 Dec 2026): corners at 80 %, slows down later.
//   0 = previous version, proven on the track: corners at 70 %.
// Change the number below and run `make`, or choose it from the build without
// editing this file:   make LIDAR_FLAGS="-DFAST_MODE=0"
#ifndef FAST_MODE
#define FAST_MODE 1
#endif
// Each speed can also be set on its own from the build, e.g.
//   make LIDAR_FLAGS="-DSPEED_STRAIGHT=80 -DSPEED_CORNER=60"
#if FAST_MODE
  #define FAST_SPEED_CORNER       80     // above 70 % the turning model is extrapolated (calibrated up to 4 r/s)
  #define FAST_SPEED_FIRST_OUTER  50
  #define FAST_SPEED_FIRST_INNER  70
  #define FAST_SPEED_FINISH       70
  #define FAST_CORNER_APPROACH_MM 1300
#else
  #define FAST_SPEED_CORNER       70
  #define FAST_SPEED_FIRST_OUTER  30
  #define FAST_SPEED_FIRST_INNER  50
  #define FAST_SPEED_FINISH       50
  #define FAST_CORNER_APPROACH_MM 1500
#endif
#ifndef SPEED_STRAIGHT
#define SPEED_STRAIGHT 100       // straights, far from the next corner (same in both modes: motor maximum)
#endif
#ifndef SPEED_CORNER
#define SPEED_CORNER FAST_SPEED_CORNER             // last stretch before a corner, the turn and its exit
#endif
#ifndef SPEED_FIRST_OUTER
#define SPEED_FIRST_OUTER FAST_SPEED_FIRST_OUTER   // first straight, outer start: the driving direction is found here
#endif
#ifndef SPEED_FIRST_INNER
#define SPEED_FIRST_INNER FAST_SPEED_FIRST_INNER   // first straight, inner start
#endif
#ifndef SPEED_FINISH
#define SPEED_FINISH FAST_SPEED_FINISH             // last straight, up to the stopping point
#endif
// Front wall distance (mm) below which the car slows from SPEED_STRAIGHT to
// SPEED_CORNER. The inner wall ends with the front wall at 600 to 1000 mm, and
// the car must already be at the corner speed there.
#ifndef CORNER_APPROACH_MM
#define CORNER_APPROACH_MM FAST_CORNER_APPROACH_MM
#endif

// --- Turns --------------------------------------------------------------------
// A corner is a full-lock turn that is released before 90 deg; the exit advance
// (heading hold at +-90) completes it. After the release the car still yaws
// while the board reads the gyro (20 Hz), the motor coasts and the servo
// centres: about TURN_LAG_S seconds at the yaw rate of the turn. The yaw rate
// comes from the turning model (it depends on the speed and on the side: the
// car turns tighter to the right), so the release heading adapts by itself
// when the speed changes:   release = TURN_TARGET_DEG - yaw rate x TURN_LAG_S.
#ifndef TURN_TARGET_DEG
#define TURN_TARGET_DEG 88.0     // heading wanted when the turn has settled
#endif
#ifndef TURN_LAG_S
#define TURN_LAG_S 0.145         // measured on the robot (3 Dec 2026); TUNE with the "corner" lines of a run
#endif
#define TURN_RELEASE_MIN_DEG 45
#define TURN_RELEASE_MAX_DEG 85

// Heading hold (Spike_Forward, Spike_Advance_For_Degrees) has a fixed steering
// gain, tuned at 50 to 60 % speed. The yaw rate that a steering angle gives
// grows with the speed, so above HEADING_GAIN_SPEED the gain is lowered in the
// same proportion and the response stays as tuned.
#ifndef HEADING_GAIN_SPEED
#define HEADING_GAIN_SPEED 60
#endif

// Wheel speed (rev/s) of a speed in %, with the WRO_MAX_RPS limit applied.
static double Speed_To_Rps(int speed){
    const double rps = (speed / 100.0) * kRpsVelocidad100;
    return fmin(rps, (double)spike_compat::Spike_Get_Config().max_rps_limit);
}

// Sets the steering gain of the heading hold for "speed" (%).
static void Set_Heading_Gain(int speed){
    static int current = -1;
    if(speed == current){
        return;
    }
    current = speed;
    spike_compat::Config cfg = spike_compat::Spike_Get_Config();
    cfg.pd_output_to_steering = kPdADireccion *
        (speed > HEADING_GAIN_SPEED ? (double)HEADING_GAIN_SPEED / speed : 1.0);
    spike_compat::Spike_Update_Config(cfg);
}

// Yaw rate (deg/s, without sign) of a full-lock turn to "sentido" at "speed" (%).
static double Turn_Yaw_Rate(direction sentido, int speed){
    // Servo angle from the centre, + left: full lock is the calibrated travel.
    const double servo_deg = -(double)sentido * kDireccionRecorrido * kGradosPorUnidadServo;
    return fabs(turn_model::yaw_rate_dps(servo_deg, Speed_To_Rps(speed)));
}

// Heading (deg, without sign) at which the full-lock turn is released.
static int Turn_Release_Deg(direction sentido, int speed){
    const double release = TURN_TARGET_DEG - Turn_Yaw_Rate(sentido, speed) * TURN_LAG_S;
    return (int)lround(fmin(fmax(release, TURN_RELEASE_MIN_DEG), TURN_RELEASE_MAX_DEG));
}

// Prints the command-line usage ("Uso" = usage).
static void Uso(const char *programa){
    printf("Usage: %s [--no-display]\n"
           "  no arguments:  opens the \"Lidar Coordinates\" window (VNC) with the\n"
           "                 points, the detected walls, their distance and their angle\n"
           "  --no-display:  no window\n", programa);
}

// true while the lidar window is open (main() draws it).
static bool ventana_lidar = false;
// Set by signal_handler: Ctrl+C before the emergency stop takes over the
// signals (or when it could not open the lidar port).
static volatile sig_atomic_t ctrl_c_recibido = 0;

// Without the board nothing moves, but with the window open the lidar stays
// on screen until Ctrl+C: useful to check the lidar and the wall detection
// with the board disconnected. The emergency stop already holds the lidar
// port: Ctrl+C stops the lidar and ends the process.
static void Solo_Lidar_Hasta_Ctrl_C(void){
    Lidar_Display_Board_Missing();
    printf("No Hiwonder board: nothing moves. The window keeps showing the lidar; "
           "Ctrl+C to exit.\n");
    while(ctrl_c_recibido == 0){
        pause();
    }
}

// Drives along a section (heading 0, parallel to the outer wall) up to the next
// corner, as Oradar_S2L_Advance_Until_Right_Gap / _Left_Gap do: until the front
// wall is at <= 1100 mm and either the inner wall has ended (side distance
// >= 1350 mm) or the front wall is already at <= 500 mm. Far from the corner
// it drives at SPEED_STRAIGHT; from CORNER_APPROACH_MM on, at SPEED_CORNER.
// Leaves the motor running.
static void Straight_To_Corner(direction sentido){
    const int lado = RP_TO_ORADAR_IDX(sentido == right ? RIGHT : LEFT);
    const int frente = RP_TO_ORADAR_IDX(FRONT);

    while(ctrl_c_recibido == 0){
        Oradar_S2L_Get_Buffer(&lidar_shared_buffer[0]);
        const float front_distance = lidar_shared_buffer[frente];
        const float side_distance = lidar_shared_buffer[lado];

        if(!(((side_distance < 1350) && (front_distance > 500)) || (front_distance > 1100) || (front_distance == 0.0f))){
            break;
        }
        // A front reading of 0 is "no return": the wall is far away.
        const int speed = ((front_distance == 0.0f) || (front_distance > CORNER_APPROACH_MM))
                          ? SPEED_STRAIGHT : SPEED_CORNER;
        Set_Heading_Gain(speed);
        Spike_Forward(speed, 0);
        usleep(2000);
    }
}

// One corner, with the car at the end of the inner wall:
//   1. full-lock turn to "sentido" at SPEED_CORNER, released at the heading
//      given by the turning model (Turn_Release_Deg);
//   2. exit advance of "exit_degrees" motor degrees holding heading -90 (right
//      turn) / +90 (left turn), which completes the turn and brings the car
//      into the new section;
//   3. the outer wall (continuous along the section) gives the angle of the car
//      to the section and the yaw is redefined so that heading 0 is parallel to
//      it: gyro drift and turn errors are cancelled at every corner.
// Prints one line per corner to tune TURN_LAG_S: the heading right after the
// turn should be close to TURN_TARGET_DEG.
static void Corner(direction sentido, int exit_degrees){
    static int corner = 0;
    const int release = Turn_Release_Deg(sentido, SPEED_CORNER);

    Spike_Turn_For_Degrees(sentido == right ? der : izq, SPEED_CORNER, release);
    Spike_Center_Vehicle_Short();
    const float yaw_turn = Spike_Get_Gyro();

    Set_Heading_Gain(SPEED_CORNER);
    Spike_Advance_For_Degrees(SPEED_CORNER, exit_degrees, sentido == right ? -90 : 90);
    const float yaw_exit = Spike_Get_Gyro();

    const int angulo_correccion = Oradar_S2L_Wall_Slope(sentido == right ? LEFT : RIGHT);
    Spike_Reset_Gyro(angulo_correccion);

    corner = corner + 1;
    printf("corner %d: released at %d deg, heading after the turn %.1f, after the exit %.1f, wall angle %.1f deg\n",
           corner, release, yaw_turn, yaw_exit, angulo_correccion / 10.0);
}

// The complete Open Challenge run ("recorrido"). With the window it runs in
// its own thread (Qt requires the window to live in the main thread); without
// it, in main(). Returns 0 at the end of the run, 1 if the board or the lidar
// could not be started (nothing moves in that case).
static int Recorrido(void){

    float distancia_frente;
    float distancia_derecha;
    float distancia_izquierda;
    direction sentido;
    int v = 0;                       // corners done inside the lap loop

    // Initial Ctrl+C handler: asks the lidar thread to stop. The emergency
    // stop handler installed below (parada_emergencia) then replaces it.
    signal(SIGINT, signal_handler); /* Set interrupt for ctrl+C */
    Oradar_S2L_Init_Lidar();
    // From here on Ctrl+C (or kill, or a crash) also stops the lidar motor:
    // the emergency stop ends the process without calling
    // Oradar_S2L_Close(), and without this the lidar would keep spinning.
    {
        unsigned char parada_lidar[16];
        const int largo = Oradar_S2L_Stop_Frames(parada_lidar, sizeof(parada_lidar));
        if(largo > 0){
            try{
                Parada_Emergencia_Agregar_Puerto(Oradar_S2L_Port(), parada_lidar, largo);
            } catch(const std::exception &e){
                printf("Warning: Ctrl+C will not stop the lidar (%s)\n", e.what());
            }
        }
    }
    
    pthread_create(&writer, NULL, Oradar_S2L_Lidar_Writer_Thread, NULL);
    
    Rasp_Gpio_Init();
    // Hiwonder board instead of the SPIKE hub, no relay: opens the board,
    // centres the steering and calibrates the gyro with the robot still.
    if(Spike_Hiwonder_Init() != 0){
        if(ventana_lidar){
            Solo_Lidar_Hasta_Ctrl_C();
        }
        Rasp_Gpio_Clean();
        Oradar_S2L_Set_Terminating();
        pthread_join(writer, NULL);
        Oradar_S2L_Close();
        return 1;
    }
    Lidar_Display_Enable_Gyro();
    // Without lidar data every distance is 0, and the driving loops take 0 as
    // "no reading yet" and keep going: the robot would drive blind.
    // Wait for the first full scan (up to 50 x 100 ms = 5 s); if it does not
    // arrive, exit without moving anything.
    for(int i = 0; i < 50 && Oradar_S2L_Get_Scan_Seq() == 0; i++){
        usleep(100000);
    }
    if(Oradar_S2L_Get_Scan_Seq() == 0){
        printf("ERROR: the lidar is not sending data (no scans for 5 s). Nothing will move.\n");
        Rasp_Gpio_Clean();
        Spike_Coast_Motors();
        Spike_Close_Serial();
        Oradar_S2L_Set_Terminating();
        pthread_join(writer, NULL);
        Oradar_S2L_Close();
        return 1;
    }
    printf("Lidar ready: front %.0f mm, right %.0f mm, left %.0f mm\n",
           Lidar_Debounced_Read(RP_TO_ORADAR_IDX(FRONT)),
           Lidar_Debounced_Read(RP_TO_ORADAR_IDX(RIGHT)),
           Lidar_Debounced_Read(RP_TO_ORADAR_IDX(LEFT)));

    // Wait for the start button, then define the current heading as 0.
    Rasp_Gpio_Wait_For_Button();
    const auto inicio = std::chrono::steady_clock::now();   // run time starts at the button
    Spike_Reset_Gyro(0);
    usleep(200000); //waiting for the gyro reset

    //Spike_Center_Vehicle_Short();
    // Test (disabled): only drive straight (heading 0) until 600 mm from the
    // front wall. The steering is already centred by Spike_Hiwonder_Init().
    //Oradar_S2L_Advance_Until_Distance(50, 0, 600);

    // Full Open Challenge run.
    Spike_Center_Vehicle_Short();

    // Debug loop (disabled): print the left wall angle continuously.
    //while(1){
      //  angulo_correccion_t = Oradar_S2L_Wall_Slope(LEFT);
       // usleep(100000);
        
    //}

    // Start position: buffer indices 270 = front, 0 = right, 180 = left.
    distancia_frente = Lidar_Debounced_Read(270);
    distancia_derecha = Lidar_Debounced_Read(0);
    distancia_izquierda = Lidar_Debounced_Read(180);

    printf("right distance: %f\n", distancia_derecha);
    printf("left distance: %f\n", distancia_izquierda);
    printf("front distance: %f\n", distancia_frente);

    
    // If one side wall is farther than 800 mm the robot starts with room on
    // that side ("outer" case: slower first straight and a longer exit after
    // the first turn); otherwise both walls are close ("inner" case).
    //
    // The first straight finds the driving direction at the first corner
    // (Oradar_S2L_Advance_And_Detect_Side); then every corner is Corner() and
    // every straight is Straight_To_Corner(). The first corner is done before
    // the loop and the loop runs 11 more times: 12 corners = 3 laps.
    const bool salida_exterior = (distancia_derecha > 800) || (distancia_izquierda > 800);
    printf(salida_exterior ? "outer start case\n" : "inner start case\n");
    printf("speed mode: %s\n", FAST_MODE ? "FAST (FAST_MODE=1)" : "previous, slower (FAST_MODE=0)");
    printf("speeds: straight %d %%, corner %d %% (full-lock yaw rate %.0f deg/s right, %.0f deg/s left)\n",
           SPEED_STRAIGHT, SPEED_CORNER, Turn_Yaw_Rate(right, SPEED_CORNER), Turn_Yaw_Rate(left, SPEED_CORNER));

    // Drive to the first corner and find the driving direction.
    sentido = Oradar_S2L_Advance_And_Detect_Side(salida_exterior ? SPEED_FIRST_OUTER : SPEED_FIRST_INNER, 0);
    printf("direction: %d\n", sentido);

    if((sentido == right) || (sentido == left)){
        // right: clockwise run, inner wall on the right, outer wall on the left.
        // left: counter-clockwise run, the mirror image.
        Corner(sentido, salida_exterior ? 1350 : 600);
        // Remaining 11 corners.
        while (v < 11){
            Straight_To_Corner(sentido);
            Corner(sentido, 600);
            v = v + 1;
        }
    }
    Set_Heading_Gain(SPEED_FINISH);
    // Back in the starting section after 12 corners: stop with the front wall
    // at 1500 mm, i.e. in the middle of the 3000 mm side.
    Oradar_S2L_Advance_Until_Distance(SPEED_FINISH, 0, 1500);

    // Previous ending (disabled): chose the stop distance from the start
    // position (distances measured before the first corner).

    /*if (sentido == right){
        if(distancia_izquierda < 400){
            Oradar_S2L_Advance_Until_Distance(80, 0, 450);
            printf("outer section\n");
        }   
        else if((distancia_izquierda > 400) && (distancia_izquierda < 600)){
            Oradar_S2L_Advance_Until_Distance(80, 0, 750);
            printf("middle\n");
        }  
        else if (distancia_izquierda > 600){
            Oradar_S2L_Advance_Until_Distance(80, 0, 1000);
        printf("inner section\n");
        }

        Spike_Turn_For_Degrees(der, 100, 70);
        Spike_Center_Vehicle_Short();
        Spike_Advance_For_Degrees(80, 300, -90);

        if(distancia_frente < 1500){
            Oradar_S2L_Advance_Until_Distance(80, -90, 1400);
            printf("front part\n");
        }
        else if(distancia_frente > 1500){
            Oradar_S2L_Advance_Until_Distance(80, -90, 1850);
        printf("back part\n");
        }
    }

    else if (sentido == left){
        if(distancia_derecha < 400){
            Oradar_S2L_Advance_Until_Distance(80, 0, 450);
            printf("outer section\n");
        }   
        else if((distancia_derecha > 400) && (distancia_derecha < 600)){
            Oradar_S2L_Advance_Until_Distance(80, 0, 750);
            printf("middle\n");
        }  
        else if (distancia_derecha > 600){
            Oradar_S2L_Advance_Until_Distance(80, 0, 1000);
            printf("inner section\n");
        }

        Spike_Turn_For_Degrees(izq, 100, 70);
        Spike_Center_Vehicle_Short();
        Spike_Advance_For_Degrees(80, 300, 90);

        if(distancia_frente < 1500){
            Oradar_S2L_Advance_Until_Distance(80, 90, 1400);
            printf("back part\n");
        }
        else if(distancia_frente > 1500){
            Oradar_S2L_Advance_Until_Distance(80, 90, 1850);
            printf("front part\n");
        }

    }*/

    printf("run time: %.1f s from the start button to the stop\n",
           std::chrono::duration<double>(std::chrono::steady_clock::now() - inicio).count());
    printf("finished");
    
    Rasp_Gpio_Clean();
    Spike_Coast_Motors();
    Spike_Close_Serial();

    // Stop and join the writer thread before releasing the lidar driver it
    // still reads from, otherwise Close() can delete the driver object while
    // the thread is mid-scan (use-after-free).
    Oradar_S2L_Set_Terminating();
    pthread_join(writer, NULL);
    Oradar_S2L_Close();

    return 0;
}

// Run thread state, used when the lidar window owns the main thread.
static volatile int recorrido_terminado = 0;   // 1 = run finished, close the window
static int recorrido_resultado = 0;            // return value of Recorrido()

// pthread wrapper around Recorrido().
static void *Recorrido_Thread(void *arg){
    (void)arg;
    recorrido_resultado = Recorrido();
    recorrido_terminado = 1;
    return NULL;
}

// Entry point. Options: --no-display (no lidar window), --help / -h.
// Without a window (or without DISPLAY) the run executes in this thread;
// otherwise it runs in a second thread while this one draws the window.
int main(int argc, char **argv){

    bool no_display = false;
    for(int i = 1; i < argc; i++){
        if(strcmp(argv[i], "--no-display") == 0){
            no_display = true;
        } else if(strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0){
            Uso(argv[0]);
            return 0;
        } else {
            printf("Unknown argument: %s\n", argv[i]);
            Uso(argv[0]);
            return 1;
        }
    }

    if(no_display || !Lidar_Display_Available()){
        return Recorrido();
    }

    // The window only reads the lidar and the gyro: the run is the same with
    // or without it. It closes when the run ends.
    pthread_t recorrido;
    ventana_lidar = true;
    if(pthread_create(&recorrido, NULL, Recorrido_Thread, NULL) != 0){
        printf("Warning: could not create the run thread; continuing without the window.\n");
        ventana_lidar = false;
        return Recorrido();
    }
    Lidar_Display_Loop(&recorrido_terminado);
    pthread_join(recorrido, NULL);
    return recorrido_resultado;
}

// SIGINT handler used until the emergency stop is installed: tells the lidar
// thread and loops to finish, and restores the default action for a second Ctrl+C.
void signal_handler(int signum){
    ctrl_c_recibido = 1;
    printf("\nCtrl+C detected\n");
    Oradar_S2L_Set_Terminating();
    signal(SIGINT, SIG_DFL);
}
