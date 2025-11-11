/*
                  Angle of Arrival Estimation with ESP32 and SPH0645 MEMS Microphones
                  ESP32-DEVKIT-V1 Microcontroller
                  2 SPH0645 AS LEFT AND RIGHT CHANNEL
                  GCC-PHAT ALGORITHM APPLIED FOR DOA Calculation

*/

#include <Arduino.h>
#include <driver/i2s.h>      // For handling I2S audio interface
#include <arduinoFFT.h>      // FFT transform library 
#include <math.h>        

// ==== USER CONFIGURATION ====
#define I2S_PORT            I2S_NUM_0
#define SAMPLE_RATE         64000                // Sampling frequency in Hz
#define I2S_BITS_PER_SAMPLE I2S_BITS_PER_SAMPLE_32BIT
#define BLOCK_SIZE          1024                 // FFT size & DMA buf length

#define MIC_DISTANCE        0.10                 // Distance between microphone (10 cm)
#define SPEED_OF_SOUND      343.2                // speed of sound in m/s

// Voice-band detection narrowed to ±50 Hz around our 1 kHz test tone
#define VOICE_BAND_LOW      950.0    // Lower limit of band-pass in Hz
#define VOICE_BAND_HIGH     1050.0   // Upper limit of band-pass in Hz
#define ENERGY_THRESHOLD    16400000 //  Minimum energy to consider a tone present

// If your “right” shows up as negative angles, set this to −1 (depending on the wiring)
#define ANGLE_SIGN_CORRECTION  1

// I2S pin assignments
#define I2S_BCLK    26
#define I2S_WS      25
#define I2S_DATA    22

arduinoFFT FFT;

//Buffers for audio and processing 
uint32_t i2s_buf[BLOCK_SIZE * 2];                       //RAW I2S buffer (stero interLeaved)
double mic1[BLOCK_SIZE], mic2[BLOCK_SIZE];              //Time-domain audio
double vReal1[BLOCK_SIZE], vImag1[BLOCK_SIZE];          //FFT inputs for microphone 1 
double vReal2[BLOCK_SIZE], vImag2[BLOCK_SIZE];          //FFT inputs for microphone 2
double crossReal[BLOCK_SIZE], crossImag[BLOCK_SIZE];    //GCC-PHAT cross-spectrum

void setup() {
  Serial.begin(115200);
  //Configuration Part for Stereo Microphone Inputs 
  i2s_config_t i2s_config = {
    .mode = i2s_mode_t(I2S_MODE_MASTER | I2S_MODE_RX),
    .sample_rate = SAMPLE_RATE,
    .bits_per_sample = I2S_BITS_PER_SAMPLE,
    .channel_format = I2S_CHANNEL_FMT_RIGHT_LEFT,       // Stereo mode
    .communication_format = I2S_COMM_FORMAT_STAND_MSB,
    .intr_alloc_flags = 0,
    .dma_buf_count = 4,
    .dma_buf_len = BLOCK_SIZE,
    .use_apll = false,
    .tx_desc_auto_clear = false,
    .fixed_mclk = 0
  }; 
  
  i2s_pin_config_t pin_config = {         //I2S Pins
    .bck_io_num   = I2S_BCLK,             //BClk pin
    .ws_io_num    = I2S_WS,               //Left/Right Pin
    .data_out_num = I2S_PIN_NO_CHANGE,     
    .data_in_num  = I2S_DATA              //Dout Pin
  };
  i2s_driver_install(I2S_PORT, &i2s_config, 0, NULL);    // Initialize I2S driver
  i2s_set_pin(I2S_PORT, &pin_config);                    // Apply pin configuration
}

void loop() {
  size_t bytes_read;  
  // 1. Read audio samples from both microphones (interleaved)
  i2s_read(I2S_PORT, i2s_buf, sizeof(i2s_buf), &bytes_read, portMAX_DELAY);

  /*
  The SPH0645 digital MEMS microphone outputs 24-bit PCM samples, but the ESP32 reads I2S in 32-bit chunk
  But the actual audio data is only in the lower 24 bits, and the upper 8 bits are either zeros or unused.
   So we want to remove those upper 8 bits
  */

  for (int i = 0; i < BLOCK_SIZE; i++) { 
    int32_t sL = int32_t(i2s_buf[2*i]   >> 8);          // Mic1 (Left)
    int32_t sR = int32_t(i2s_buf[2*i+1] >> 8);          // Mic2 (Right)
    mic1[i] = double(sL);
    mic2[i] = double(sR);
  }
  // 3. Remove DC offset from both signal
  double m1=0, m2=0;
  for (int i = 0; i < BLOCK_SIZE; i++) {
    m1 += mic1[i];  m2 += mic2[i];
  }
  m1/=BLOCK_SIZE;  m2/=BLOCK_SIZE;
  for (int i = 0; i < BLOCK_SIZE; i++) {
    vReal1[i] = mic1[i]-m1;  vImag1[i]=0.0;
    vReal2[i] = mic2[i]-m2;  vImag2[i]=0.0;
  }

  // 4. Apply Hamming window + FFT to both channels
  FFT.Windowing(vReal1, BLOCK_SIZE, FFT_WIN_TYP_HAMMING, FFT_FORWARD);
  FFT.Compute(vReal1, vImag1, BLOCK_SIZE, FFT_FORWARD);
  FFT.Windowing(vReal2, BLOCK_SIZE, FFT_WIN_TYP_HAMMING, FFT_FORWARD);
  FFT.Compute(vReal2, vImag2, BLOCK_SIZE, FFT_FORWARD);

  // 5. Compute energy in 950–1050 Hz range to detect tone presence
  int idxLow  = int(VOICE_BAND_LOW  * BLOCK_SIZE / SAMPLE_RATE);
  int idxHigh = int(VOICE_BAND_HIGH * BLOCK_SIZE / SAMPLE_RATE);
  double bandEnergy=0;
  for (int k=idxLow; k<=idxHigh; k++){
    bandEnergy += sqrt(vReal1[k]*vReal1[k] + vImag1[k]*vImag1[k]);
  }
  // 6. Rising-edge detection: only trigger once per tone burst
  static bool wasActive=false;
  bool isActive = (bandEnergy>ENERGY_THRESHOLD);
  if (!isActive) {
    wasActive=false;
    return;
  }

  if (!wasActive) {
    wasActive=true;

    // 7. Cross-spectrum: GCC-PHAT (phase-based localization)
    double fAlias = SPEED_OF_SOUND/(2.0*MIC_DISTANCE);           // Spatial alias limit
    int idxAlias = int(fAlias*BLOCK_SIZE/SAMPLE_RATE);           // Max safe bin index

    for (int k=0; k<BLOCK_SIZE; k++){
      if (k<idxLow || k>min(idxHigh,idxAlias)){
        crossReal[k]=0; crossImag[k]=0;
      } else {
        double a=vReal1[k], b=vImag1[k], c=vReal2[k], d=vImag2[k];
        double numRe = a*c + b*d;
        double numIm = b*c - a*d;
        double mag = sqrt(a*a+b*b)*sqrt(c*c+d*d)+1e-12;
        crossReal[k]=numRe/mag;
        crossImag[k]=numIm/mag;
      }
    }

    FFT.Compute(crossReal, crossImag, BLOCK_SIZE, FFT_REVERSE);

    double dtMax = MIC_DISTANCE/SPEED_OF_SOUND;
    int maxLagSamples = int(dtMax*SAMPLE_RATE + 0.5);
    double bestVal=-1e9; int bestIdx=0;
    for (int i=0; i<BLOCK_SIZE; i++){
      int shift = (i<=BLOCK_SIZE/2)?i:i-BLOCK_SIZE;
      if (abs(shift)<=maxLagSamples && crossReal[i]>bestVal){
        bestVal=crossReal[i]; bestIdx=i;
      }
    }
    //Convert peak index to time delay
    int shift = (bestIdx<=BLOCK_SIZE/2)?bestIdx:bestIdx-BLOCK_SIZE;
    double deltaT = double(shift)/SAMPLE_RATE;
    if (fabs(deltaT)>dtMax) deltaT = deltaT>0 ? dtMax : -dtMax;

    //Convert delay to angle of arrival
    double rawAngle = asin(deltaT*SPEED_OF_SOUND/MIC_DISTANCE)*180.0/M_PI;
    double angle = ANGLE_SIGN_CORRECTION*rawAngle;

    //Results
    Serial.print("AoA = ");
    Serial.print(angle,1);
    Serial.print("°   Δt = ");
    Serial.print(deltaT,6);
    Serial.println(" s");
  }
  //waiting for the next detection
  delay(20);
}
