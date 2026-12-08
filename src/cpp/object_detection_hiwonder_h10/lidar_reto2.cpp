// Obstacle Challenge (reto 2): drive forward until the LiDAR reads a given
// distance straight ahead, then stop with the selected brake type, as in
// object_detection_original_h10/Oradar_S2L.cpp. Reads the LiDAR buffer of the
// Open Challenge driver (src/ondevice/Oradar_S2L.cpp: RPLidar S2L or Oradar
// MS200, the same driver the Open Challenge proved on the track).

#include "Oradar_S2L.h"
#include "spike.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <unistd.h>

// Defined in object_detection.cpp (same executable).
float Distance_To_Wall(const direction side);

// Drives with Spike_Forward(vel, referencia) (speed in %, heading in deg)
// until the front LiDAR distance is <= distancia_objetivo (same unit as the
// LiDAR buffer, mm) or the program is terminating. Polls about every 1 ms.
// Brake: Hold or Brake -> motors hold; otherwise they coast. Blocks.
void Oradar_S2L_Advance_Until_Distance(int vel, int referencia, int distancia_objetivo, Brake_type brake,  bool deceleration){
    float lidar[360];
    Oradar_S2L_Get_Buffer(&lidar[0]);
    float distancia_frente = Distance_To_Wall(front);
    float final_speed = (float)vel;

    // 0 = no reading yet for that degree: keep driving, as in the original.
    while((terminating_main == 0) && ((distancia_frente > distancia_objetivo) || (distancia_frente == 0.0f))){
        Spike_Forward(final_speed, referencia);
        usleep(1000);
        Oradar_S2L_Get_Buffer(&lidar[0]);
        distancia_frente = Distance_To_Wall(front);

        if(((distancia_frente - distancia_objetivo) < 240) && (deceleration == true))
        {
            if(final_speed > 20)
            {
                final_speed = final_speed - 0.4;
            }
        }
    }
    printf("exit distance = %f\n", distancia_frente);
    if((brake == Hold) || (brake == Brake)){
        Spike_Hold_Motors();
    }
    else{
        Spike_Coast_Motors();
    }
}

// Same as Oradar_S2L_Advance_Until_Distance, but stops on the distance to the
// SIDE wall the robot is heading to, measured with the ray that is
// perpendicular to that wall, whatever the robot heading. The side comes from
// the sign of referencia: > 0 (e.g. 55) -> left wall, <= 0 (e.g. -55) -> right
// wall. The ray is chosen from the current yaw (yaw 0 = parallel to the walls,
// as Spike_Reset_Gyro leaves it at the start of each section): buffer 180 =
// left, 0 = right, the index grows clockwise, so
//   left wall  -> index 180 + yaw   (yaw +55 -> 235, 35 deg left of the nose)
//   right wall -> index   0 + yaw   (yaw -55 -> 305, 35 deg right of the nose)
// The distance is the median of the valid rays (> 0) in index +-2, to reject a
// single bad ray. 0 valid rays = no reading: keep driving, as the original.
// No distance or time cap: it drives until the wall is that close or the
// program is terminating. Polls about every 1 ms. Blocks.
void Oradar_S2L_Advance_Until_Side_Distance(int vel, int referencia, int distancia_objetivo, Brake_type brake){
    const int base = (referencia > 0) ? 180 : 0;
    float lidar[360];
    float distancia_lado = 0.0f;
    int indice = base;

    auto medir = [&]() {
        Oradar_S2L_Get_Buffer(&lidar[0]);
        indice = (((base + (int)std::lround(Spike_Get_Gyro())) % 360) + 360) % 360;
        float validos[5];
        int n = 0;
        for (int k = -2; k <= 2; k++) {
            const float d = lidar[(indice + k + 360) % 360];
            if (d > 0.0f) validos[n++] = d;
        }
        if (n == 0) return 0.0f;
        std::sort(validos, validos + n);
        return validos[n / 2];
    };

    distancia_lado = medir();
    while((terminating_main == 0) && ((distancia_lado > distancia_objetivo) || (distancia_lado == 0.0f))){
        Spike_Forward(vel, referencia);
        usleep(1000);
        distancia_lado = medir();
    }
    printf("exit side distance = %f (ray %d)\n", distancia_lado, indice);
    if((brake == Hold) || (brake == Brake)){
        Spike_Hold_Motors();
    }
    else{
        Spike_Coast_Motors();
    }
}

void Oradar_S2L_Backwards_Until_Distance(int vel, int referencia, int distancia_objetivo, Brake_type brake){
    float lidar[360];
    Oradar_S2L_Get_Buffer(&lidar[0]);
    float distancia_frente = Distance_To_Wall(front);

    // 0 = no reading yet for that degree: keep driving, as in the original.
    while((terminating_main == 0) && ((distancia_frente < distancia_objetivo) || (distancia_frente == 0.0f))){
        Spike_Forward(((-1)*vel), referencia);
        usleep(1000);
        Oradar_S2L_Get_Buffer(&lidar[0]);
        distancia_frente = Distance_To_Wall(front);
    }
    printf("exit distance = %f\n", distancia_frente);
    if((brake == Hold) || (brake == Brake)){
        Spike_Hold_Motors();
    }
    else{
        Spike_Coast_Motors();
    }
}