#include <stdio.h>
#include <raylib.h>
#include <signal.h>
#include <math.h>
#include <string.h>
#include <assert.h>
#include <pthread.h>
#include <math.h>
#include <complex.h>

#include <SDL3/SDL.h>
#include <SDL3/SDL_audio.h>
#include <SDL3/SDL_events.h>

#define RAYGUI_IMPLEMENTATION

#define GUI_WINDOW_FILE_DIALOG_IMPLEMENTATION
#include "gui_window_file_dialog.h"

const int SCREEN_WIDTH          = 1200;
const int SCREEN_HEIGHT         = 675;
const int FONT_SIZE             = 24;
const int DESIRED_CHANNEL       = 2;
const int DESIRED_SAMPLE_RATE   = 44100;
const int DESIRED_SAMPLE_SIZE   = 32;
const float MIN_HEARABLE_FREQS  = 20.0f;
const float MAX_HEARABLE_FREQS  = 5000.0f;
const float DEFAULT_SONG_VOLUME = 0.5f;

typedef enum RecordingState {
    IDLE,
    RECORDING,
    RECORDED,
    PAUSE,
    RESET,
    PLAYBACK,
    PLAYING
} RecordingState;

#define MAX_SAMPLE_LEN 1024*1024
typedef struct Samples {
    float data[MAX_SAMPLE_LEN];
    int length;
} Samples;

typedef struct Record {
    char name[64];
    Sound sound; 
    float volume;
} Record;

#define MAX_RECORDED_SOUND 10
typedef struct Records {
    Record data[MAX_RECORDED_SOUND];
    int length;
} Records;

typedef struct Song {
    int id;
    char name[64];
    char time_length_text[8];
    Music music; 
    float volume;
} Song;

#define MAX_MUSIC_LIST 15
typedef struct Musics {
    Song data[MAX_RECORDED_SOUND];
    int length;
} Musics;

#define MAX_AMPLITUDES 512
typedef struct Amplitudes {
    float data[MAX_AMPLITUDES];
    int start_index;
    int end_index;
} Amplitudes;

#define MAX_FREQS 256
typedef struct Freqs {
    float data[MAX_FREQS];
    int length;
} Freqs;

typedef struct AudioFrame {
    float left;
    float right;
} AudioFrame;

#define MAX_AUDIO_SAMPLE_LEN (1 << 13)
typedef struct AudioSample {
    float data[MAX_SAMPLE_LEN];
    int length;
} AudioSample;

RecordingState state           = IDLE;
SDL_AudioStream *record_stream = NULL;
Samples samples                = {0};
Records recorded_audio_list    = {0};
Musics song_list               = {0};
AudioSample audio_samples      = {0};
Amplitudes amplitudes          = {0};
Freqs freqs                    = {0};
static bool is_recording       = false;
bool exit_window               = {0};
float base_record_time_second  = -1;
Song played_song               = {0};

// Fast Fourier Transform
//--------------------------------------------------------------------
void fft(float *in, float complex *out, int stride, int n)
{
    if (n <= 1) {
        out[0] = in[0];
        return;
    }

    // NOTE(wesly): Must be the power of two
    assert((n != 0) && ((n & (n - 1)) == 0));

    fft(in, out, stride*2, n/2);
    fft(in+stride, out+n/2, stride*2, n/2);

    for (int i = 0; i < n/2; i++)
    {
        float complex T = cexp(-2.0f*I*M_PI*i/n)*out[i + n/2];
        float complex left = out[i] + T;
        float complex right = out[i] - T;
        out[i] = left;
        out[i + n/2] = right;
    }
}

bool is_first_record()
{
    return base_record_time_second == -1;
}

void handle_sigint(int sig)
{
    exit_window = true;
}

void append_amplitudes(float new_data)
{

    if (amplitudes.start_index == 0 && amplitudes.end_index == 0)
    {
        amplitudes.data[amplitudes.end_index++] = new_data;
        return;
    }

    if (amplitudes.end_index >= MAX_AMPLITUDES) {
        amplitudes.end_index = 0;
        amplitudes.data[amplitudes.end_index++] = new_data;
        amplitudes.start_index = amplitudes.end_index + 1;
        return;
    }

    amplitudes.data[amplitudes.end_index++] = new_data;
    if (amplitudes.start_index >= amplitudes.end_index)
    {
        amplitudes.start_index = (amplitudes.start_index + 1) % MAX_AMPLITUDES;
    }
}

float amp(float complex z)
{
    return sqrtf(
            crealf(z)*crealf(z) +
            cimagf(z)*cimagf(z));
}

void music_callback(void *buffer_data, unsigned int frame_count)
{
    AudioFrame *frames = (AudioFrame*)buffer_data;

    // Amplitudes
    //--------------------------------------------------------------------
    float avg = 0;
    for(size_t i = 0; i < frame_count; ++i) 
    {
        float v = frames[i].left;
        avg += v*v;
    }
    append_amplitudes(sqrtf(avg / frame_count));

    // Freqs
    //--------------------------------------------------------------------
    if (audio_samples.length >= MAX_AUDIO_SAMPLE_LEN) 
    {
        float complex out[MAX_AUDIO_SAMPLE_LEN];
        fft(audio_samples.data, out, 1, MAX_AUDIO_SAMPLE_LEN);
        
        // Find max
        //--------------------------------------------------------------------
        int m = 0;
        for (float f = MIN_HEARABLE_FREQS; f < MAX_HEARABLE_FREQS; f *= 1.06)
        {
            int curr_out = (int)(f*(MAX_AUDIO_SAMPLE_LEN/(float)DESIRED_SAMPLE_RATE));
            float a  = amp(out[curr_out]);
            if (a > m) m = a;
        }

        // Generate freqs
        //--------------------------------------------------------------------
        freqs.length = 0;
        float prev_f = MIN_HEARABLE_FREQS;
        for (float f = MIN_HEARABLE_FREQS; f < MAX_HEARABLE_FREQS; f *= 1.06)
        {
            int start_idx = (int)(prev_f*(MAX_AUDIO_SAMPLE_LEN/(float)DESIRED_SAMPLE_RATE));
            int end_idx = (int)(f*(MAX_AUDIO_SAMPLE_LEN/(float)DESIRED_SAMPLE_RATE));

            float avg = 0;
            int n = 0;
            for (int curr_idx = start_idx; curr_idx <= end_idx; ++curr_idx) {
                avg += amp(out[curr_idx])/m;
                ++n;
            } 
            avg /= n;
            if (avg > 0.0001) freqs.data[freqs.length++] = avg;
            prev_f = f;
        }

        int total_copied = audio_samples.length - frame_count;
        memmove(audio_samples.data, audio_samples.data+frame_count, total_copied*sizeof(float));
        audio_samples.length = total_copied;
    }
    int n = frame_count;
    if (frame_count > MAX_AUDIO_SAMPLE_LEN) n = MAX_AUDIO_SAMPLE_LEN;
    if (audio_samples.length + n > MAX_AUDIO_SAMPLE_LEN) n = MAX_AUDIO_SAMPLE_LEN - audio_samples.length;
    for (int i = 0; i < n; ++i) audio_samples.data[audio_samples.length++] = frames[i].left;
}

void SDL_record_callback(void *userdata, SDL_AudioStream *stream, int additional_amount, int total_amount)
{
    (void)userdata;

    int new_sample_count = additional_amount / sizeof(float);
    int remaining_sample_count = MAX_SAMPLE_LEN - samples.length;

    if (new_sample_count > remaining_sample_count) new_sample_count = remaining_sample_count;
    if (new_sample_count <= 0) return;
    
    int got = SDL_GetAudioStreamData(stream, &samples.data[samples.length], new_sample_count*sizeof(float));
    samples.length += got/sizeof(float);
}

void append_record(Record record)
{
    if (recorded_audio_list.length >= MAX_RECORDED_SOUND) 
    {
        printf("TODO: Implement dynamic sounds array\n");
        --recorded_audio_list.length;
    }; 
    recorded_audio_list.data[recorded_audio_list.length++] = record;
}

void append_song(Song song)
{
    if (song_list.length >= MAX_MUSIC_LIST) 
    {
        printf("TODO: Implement dynamic sound array\n");
        --song_list.length;
    }; 
    song_list.data[song_list.length++] = song;
}


const float DEFAULT_VOLUME = 1.0f;

Record capture_recorded() 
{
    Wave wave       = {0};
    wave.frameCount = samples.length/2;
    wave.sampleRate = DESIRED_SAMPLE_RATE;
    wave.sampleSize = DESIRED_SAMPLE_SIZE;
    wave.channels   = DESIRED_CHANNEL;
    wave.data       = samples.data;

    Sound new_sound = LoadSoundFromWave(wave);
    SetSoundVolume(new_sound, DEFAULT_VOLUME);

    Record record = {0};
    sprintf(record.name, "Item %d", recorded_audio_list.length);
    record.sound = new_sound;
    record.volume = DEFAULT_VOLUME;
    return record ;
}

bool start_mic_recording()
{
    assert(record_stream != NULL);
    if (is_recording) return true;
    if (!SDL_ResumeAudioStreamDevice(record_stream))
    {
        fprintf(stderr, "SDL_ResumeAudioStreamDevice(record_stream), reason: %s\n", SDL_GetError());
        return false;
    }
    is_recording = true;
    return true;
}

bool pause_mic_recording()
{
    assert(record_stream != NULL);
    if (!is_recording) return true;
    if (!SDL_PauseAudioStreamDevice(record_stream))
    {
        fprintf(stderr, "SDL_PauseAudioStreamDevice(record_stream), reason: %s\n", SDL_GetError());
        return false;
    }
    is_recording = false;
    return true;
}

void* PlaySoundWithLoopback(void* arg) 
{
    while (true)
    {
        // NOTE(wesly): maybe need mutex here 
        for (int i = 0; i < recorded_audio_list.length; ++i) 
        {
            Record *rec = &recorded_audio_list.data[i];
            SetSoundVolume(rec->sound, rec->volume);
            if (!IsSoundPlaying(rec->sound)) {
                PlaySound(rec->sound);
            }
        };
    }
}

bool stop_mic_recording()
{
    assert(record_stream != NULL);
    if (!SDL_PauseAudioStreamDevice(record_stream))
    {
        fprintf(stderr, "SDL_PauseAudioStreamDevice(record_stream), reason: %s\n", SDL_GetError());
        return false;
    }
    is_recording = false;
    Record captured = capture_recorded();
    append_record(captured);
    samples.length = 0;
    return true;
}

void set_played_song(Song song)
{
    if (IsMusicValid(played_song.music))
    {
        DetachAudioStreamProcessor(played_song.music.stream, music_callback);
        StopMusicStream(played_song.music);
        // UnloadMusicStream(played_song.music);
    }
    assert(IsMusicValid(song.music));
    played_song = song;
    PlayMusicStream(played_song.music); PauseMusicStream(played_song.music);
    AttachAudioStreamProcessor(played_song.music.stream, music_callback);
}


void InitSDLAudio()
{
    if (!SDL_Init(SDL_INIT_AUDIO))
    {
        fprintf(stderr, "Failed to initialize SDL: %s\n", SDL_GetError());
        exit(0);
    }

    SDL_AudioSpec desired_spec = {0};
    SDL_zero(desired_spec);
    desired_spec.format = SDL_AUDIO_F32;
    desired_spec.channels = DESIRED_CHANNEL;
    desired_spec.freq = DESIRED_SAMPLE_RATE;
    record_stream = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_RECORDING, &desired_spec, &SDL_record_callback, NULL);
    if (!record_stream) 
    {
        fprintf(stderr, "Failed to OpenAudioDeviceStream record, reason: %s\n", SDL_GetError());
        exit(0);
    } 
}

void DrawRecordedList(int *scrollIndex, int *active, Texture2D *giorno_texture)
{
    Rectangle bounds = {20, 20, 300, 630};
    GuiDrawRectangle(bounds, GuiGetStyle(LISTVIEW, BORDER_WIDTH), GetColor(GuiGetStyle(LISTVIEW, BORDER)), GetColor(GuiGetStyle(DEFAULT, BACKGROUND_COLOR)));     // Draw background
                                                                                                                                                                  
    // Music Title
    //--------------------------------------------------------------------
    {
        GuiDrawText("Now playing :", (Rectangle){bounds.x, bounds.y+310, 300, 20}, TEXT_ALIGN_CENTER, GetColor(GuiGetStyle(LISTVIEW, TEXT_COLOR_NORMAL)));
        const int previousTextSize = GuiGetStyle(DEFAULT, TEXT_SIZE);
        GuiSetStyle(DEFAULT, TEXT_SIZE, 40);
        DrawTexturePro(*giorno_texture, (Rectangle) {0, 0, giorno_texture->width, giorno_texture->height}, (Rectangle) {bounds.x, bounds.y, 300, 300}, (Vector2) {0, 0}, 0.0f, WHITE);
        GuiDrawText("il vento d'oro.wav", (Rectangle){bounds.x, bounds.y+340, 300, 30}, TEXT_ALIGN_CENTER, GetColor(GuiGetStyle(LISTVIEW, TEXT_COLOR_NORMAL)));
        GuiSetStyle(DEFAULT, TEXT_SIZE, previousTextSize);
    }
    // Playlist
    //--------------------------------------------------------------------
    {
        Rectangle playlist_bounds = (Rectangle){bounds.x, bounds.y+380, 300, bounds.height-20-300-30-30};
        GuiDrawRectangle(playlist_bounds, GuiGetStyle(LISTVIEW, BORDER_WIDTH), GetColor(GuiGetStyle(LISTVIEW, BORDER)), GetColor(GuiGetStyle(DEFAULT, BACKGROUND_COLOR)));
        GuiDrawRectangle((Rectangle){playlist_bounds.x, playlist_bounds.y, playlist_bounds.width, 30}, GuiGetStyle(LISTVIEW, BORDER_WIDTH), GetColor(GuiGetStyle(LISTVIEW, BORDER)), GetColor(GuiGetStyle(DEFAULT, BACKGROUND_COLOR)));
        GuiDrawText("Playlist : ", (Rectangle){playlist_bounds.x+10, playlist_bounds.y, playlist_bounds.width, 30}, TEXT_ALIGN_LEFT, GetColor(GuiGetStyle(LISTVIEW, TEXT_COLOR_NORMAL)));
        playlist_bounds.y += 30;
        playlist_bounds.height -= 30;

        const int count = song_list.length;
        Song *items = song_list.data;
        int *focus = NULL;
        int *click = NULL;
        int itemFocused = (focus == NULL)? -1 : *focus;
        int itemClicked = (click == NULL)? -1 : *click;

        GuiState state = guiState;

        int prevListItemsHeightStyle = GuiGetStyle(LISTVIEW, LIST_ITEMS_HEIGHT);
        GuiSetStyle(LISTVIEW, LIST_ITEMS_HEIGHT, 40);

        // Check if scroll bar is needed
        bool useScrollBar = false;
        if ((GuiGetStyle(LISTVIEW, LIST_ITEMS_HEIGHT) + GuiGetStyle(LISTVIEW, LIST_ITEMS_SPACING))*count > playlist_bounds.height) useScrollBar = true;

        // Define base item rectangle [0]
        Rectangle itemBounds = { 0 };
        itemBounds.x = playlist_bounds.x + GuiGetStyle(LISTVIEW, LIST_ITEMS_SPACING);
        itemBounds.y = playlist_bounds.y + GuiGetStyle(LISTVIEW, LIST_ITEMS_SPACING) + GuiGetStyle(DEFAULT, BORDER_WIDTH);
        itemBounds.width = playlist_bounds.width - 2*GuiGetStyle(LISTVIEW, LIST_ITEMS_SPACING) - GuiGetStyle(DEFAULT, BORDER_WIDTH);
        itemBounds.height = (float)GuiGetStyle(LISTVIEW, LIST_ITEMS_HEIGHT);
        if (useScrollBar) itemBounds.width -= GuiGetStyle(LISTVIEW, SCROLLBAR_WIDTH);

        // Get items on the list
        int visibleItems = (int)playlist_bounds.height/(GuiGetStyle(LISTVIEW, LIST_ITEMS_HEIGHT) + GuiGetStyle(LISTVIEW, LIST_ITEMS_SPACING));
        if (visibleItems > count) visibleItems = count;

        int startIndex = (scrollIndex == NULL)? 0 : *scrollIndex;
        if ((startIndex < 0) || (startIndex > (count - visibleItems))) startIndex = 0;
        int endIndex = startIndex + visibleItems;

        // Update control
        //--------------------------------------------------------------------
        if ((state != STATE_DISABLED) && !guiLocked && !guiControlExclusiveMode)
        {
            Vector2 mousePoint = GUI_POINTER_POSITION;

            // Check mouse inside list view
            if (CheckCollisionPointRec(mousePoint, playlist_bounds))
            {
                state = STATE_FOCUSED;

                // Check focused and selected item
                for (int i = 0; i < visibleItems; i++)
                {
                    if (CheckCollisionPointRec(mousePoint, itemBounds))
                    {
                        itemFocused = startIndex + i;
                        if (GUI_BUTTON_RELEASED) itemClicked = startIndex + i;
                        break;
                    }

                    // Update item rectangle y position for next item
                    itemBounds.y += (GuiGetStyle(LISTVIEW, LIST_ITEMS_HEIGHT) + GuiGetStyle(LISTVIEW, LIST_ITEMS_SPACING));
                }

                if (useScrollBar)
                {
                    float scrollDelta = GUI_SCROLL_DELTA;
                    startIndex -= (int)scrollDelta;

                    if (startIndex < 0) startIndex = 0;
                    else if (startIndex > (count - visibleItems)) startIndex = count - visibleItems;

                    endIndex = startIndex + visibleItems;
                    if (endIndex > count) endIndex = count;
                }
            }
            else {
                itemFocused = -1;
                itemClicked = -1;
            }

            // Reset item rectangle y to [0]
            itemBounds.y = playlist_bounds.y + GuiGetStyle(LISTVIEW, LIST_ITEMS_SPACING) + GuiGetStyle(DEFAULT, BORDER_WIDTH);
        }

        const int previousTextSize = GuiGetStyle(DEFAULT, TEXT_SIZE);
        GuiSetStyle(DEFAULT, TEXT_SIZE, 20);

        // Draw visible items
        for (int i = 0; ((i < visibleItems) && (items != NULL)); i++)
        {
            GuiDrawRectangle(itemBounds, GuiGetStyle(LISTVIEW, LIST_ITEMS_BORDER_WIDTH), GetColor(GuiGetStyle(LISTVIEW, BORDER_COLOR_NORMAL)), BLANK);

            Rectangle textBounds = GetTextBounds(LISTVIEW, itemBounds);
            const int textPadding = 10;
            textBounds.x += textPadding;
            textBounds.width -= textPadding;

            // Draw item
            if ((startIndex + i) == itemFocused || items[startIndex + i].id == played_song.id) // Item is hovered or playing
            {
                GuiDrawRectangle(itemBounds, GuiGetStyle(LISTVIEW, LIST_ITEMS_BORDER_WIDTH), GetColor(GuiGetStyle(LISTVIEW, BORDER_COLOR_FOCUSED)), GetColor(GuiGetStyle(LISTVIEW, BASE_COLOR_FOCUSED)));
                GuiDrawText(items[startIndex + i].name, textBounds, TEXT_ALIGN_LEFT, GetColor(GuiGetStyle(LISTVIEW, TEXT_COLOR_NORMAL)));
            } 
            else 
            {
                GuiDrawRectangle(itemBounds, 0, GetColor(GuiGetStyle(LISTVIEW, BORDER_COLOR_DISABLED)), GetColor(GuiGetStyle(DEFAULT, BACKGROUND_COLOR)));
                GuiDrawText(items[startIndex + i].name, textBounds, TEXT_ALIGN_LEFT, GetColor(GuiGetStyle(LISTVIEW, TEXT_COLOR_NORMAL)));
            }

            if ((startIndex + i) == itemClicked)
            {
                Song clicked_song = items[startIndex + i];
                set_played_song(clicked_song);
            }

            // Update item rectangle y position for next item
            itemBounds.y += (GuiGetStyle(LISTVIEW, LIST_ITEMS_HEIGHT) + GuiGetStyle(LISTVIEW, LIST_ITEMS_SPACING));
        }
        GuiSetStyle(DEFAULT, TEXT_SIZE, previousTextSize);
        GuiSetStyle(LISTVIEW, LIST_ITEMS_HEIGHT, prevListItemsHeightStyle);

        if (useScrollBar)
        {
            Rectangle scrollBarBounds = {
                playlist_bounds.x + playlist_bounds.width - GuiGetStyle(LISTVIEW, BORDER_WIDTH) - GuiGetStyle(LISTVIEW, SCROLLBAR_WIDTH),
                playlist_bounds.y + GuiGetStyle(LISTVIEW, BORDER_WIDTH), (float)GuiGetStyle(LISTVIEW, SCROLLBAR_WIDTH),
                playlist_bounds.height - 2*GuiGetStyle(DEFAULT, BORDER_WIDTH)
            };

            // Calculate percentage of visible items and apply same percentage to scrollbar
            float percentVisible = (float)(endIndex - startIndex)/count;
            float sliderSize = playlist_bounds.height*percentVisible;

            int prevSliderSize = GuiGetStyle(SCROLLBAR, SCROLL_SLIDER_SIZE);   // Save default slider size
            int prevScrollSpeed = GuiGetStyle(SCROLLBAR, SCROLL_SPEED); // Save default scroll speed
            GuiSetStyle(SCROLLBAR, SCROLL_SLIDER_SIZE, (int)sliderSize);            // Change slider size
            GuiSetStyle(SCROLLBAR, SCROLL_SPEED, count - visibleItems); // Change scroll speed

            startIndex = GuiScrollBar(scrollBarBounds, startIndex, 0, count - visibleItems);

            GuiSetStyle(SCROLLBAR, SCROLL_SPEED, prevScrollSpeed); // Reset scroll speed to default
            GuiSetStyle(SCROLLBAR, SCROLL_SLIDER_SIZE, prevSliderSize); // Reset slider size to default
        }
        //--------------------------------------------------------------------

        if (focus != NULL) *focus = itemFocused;
        if (scrollIndex != NULL) *scrollIndex = startIndex;
    }
}

void DrawRecordMenu(float time)
{
    Rectangle bound = {340, 20, 840, 630};
    GuiDrawRectangle(bound, GuiGetStyle(LISTVIEW, BORDER_WIDTH), GetColor(GuiGetStyle(LISTVIEW, BORDER)), GetColor(GuiGetStyle(DEFAULT, BACKGROUND_COLOR)));
    const int padding = 15;

    // Amplitude Bar
    //--------------------------------------------------------------------
    Rectangle chartAmplitudeBound = {bound.x+padding, bound.y+padding, bound.width-2*padding, 200};
    GuiDrawRectangle(chartAmplitudeBound, GuiGetStyle(LISTVIEW, BORDER_WIDTH), GetColor(GuiGetStyle(LISTVIEW, BORDER)), GetColor(GuiGetStyle(DEFAULT, BACKGROUND_COLOR)));

    const int base_height = chartAmplitudeBound.height;
    {
        int i = amplitudes.end_index;
        int j = 0;

        while (i != amplitudes.start_index)
        {
            i = (i - 1); if (i < 0) i = MAX_AMPLITUDES-1;
            int height = base_height*fabsf(amplitudes.data[i]);
            float x = chartAmplitudeBound.x+chartAmplitudeBound.width-3*(j+1);
            if (x < chartAmplitudeBound.x) break;

            DrawRectangle(x, chartAmplitudeBound.y+chartAmplitudeBound.height/2-height/2, 3, height, WHITE);
            j += 2;
        }
    }
    DrawRectangle(chartAmplitudeBound.x, chartAmplitudeBound.y+chartAmplitudeBound.height/2, chartAmplitudeBound.width, 1, GRAY);
    {
        Rectangle textBound = {chartAmplitudeBound.x, chartAmplitudeBound.y, 100, 30};
        GuiDrawRectangle(textBound, GuiGetStyle(LISTVIEW, BORDER_WIDTH), GetColor(GuiGetStyle(LISTVIEW, BORDER)), GetColor(GuiGetStyle(DEFAULT, BACKGROUND_COLOR)));
        GuiDrawText("Amplitudes", textBound, TEXT_ALIGN_CENTER, GetColor(GuiGetStyle(DEFAULT, TEXT_COLOR_NORMAL)));
    }
    //--------------------------------------------------------------------

    // FFT Bar
    //--------------------------------------------------------------------
    Rectangle chartFFTBound = {bound.x+padding, chartAmplitudeBound.y+padding+chartAmplitudeBound.height, bound.width-2*padding, 200};
    GuiDrawRectangle(chartFFTBound, GuiGetStyle(LISTVIEW, BORDER_WIDTH), GetColor(GuiGetStyle(LISTVIEW, BORDER)), GetColor(GuiGetStyle(DEFAULT, BACKGROUND_COLOR)));
    const int gap = 1;
    const int items = freqs.length;
    const int total_width = round((float)chartFFTBound.width / (float)items);
    const int bar_width = total_width - gap;
    int x = chartFFTBound.x;
    for (int i = 0; i < items; ++i)
    {
        float bar_height = freqs.data[i];
        if (bar_height > 1) bar_height = 1;
        const float height = bar_height*chartFFTBound.height;

        float t = (float)i/(float)(items-1);
        const float hue = t*360.0f;
        const int bar_x = x+(i*total_width);
        const int bar_y = chartFFTBound.y+chartFFTBound.height-height;
        if (bar_x+bar_width > chartFFTBound.x + chartFFTBound.width) break;
        DrawRectangle(bar_x, bar_y, bar_width, height, ColorFromHSV(hue, 0.7f, 0.95f));
    }
    {
        Rectangle textBound = {chartFFTBound.x, chartFFTBound.y, 100, 30};
        GuiDrawRectangle(textBound, GuiGetStyle(LISTVIEW, BORDER_WIDTH), GetColor(GuiGetStyle(LISTVIEW, BORDER)), GetColor(GuiGetStyle(DEFAULT, BACKGROUND_COLOR)));
        GuiDrawText("Frequencies", textBound, TEXT_ALIGN_CENTER, GetColor(GuiGetStyle(DEFAULT, TEXT_COLOR_NORMAL)));
    }

    if (IsMusicValid(played_song.music)) {
        Rectangle control_bound = {chartFFTBound.x, chartFFTBound.y+chartFFTBound.height+padding, chartFFTBound.width, chartFFTBound.height};
        int text_width = 2*40;

        float time_played = GetMusicTimePlayed(played_song.music);
        float time_played_normalized = time_played/GetMusicTimeLength(played_song.music);
        const int minutes = (int)(time_played/60)%100;
        const int sec = (int)time_played%60;
        char time_played_text[8] = {0};
        sprintf(time_played_text, "%02d:%02d", minutes,sec);
        if (GuiSliderBar((Rectangle){control_bound.x+text_width/2, control_bound.y, control_bound.width-text_width, 20}, time_played_text, played_song.time_length_text, &time_played_normalized, 0.0, 1.0))
        {
            SeekMusicStream(played_song.music, time_played_normalized*GetMusicTimeLength(played_song.music));
        }

        int button_size = 50;
        int button_total_width = 3*button_size;
        Rectangle button_bounds = {control_bound.x + control_bound.width/2-button_total_width/2, control_bound.y+20+padding, button_total_width, button_size};
        GuiSetIconScale(2);
        GuiButton((Rectangle) {button_bounds.x, button_bounds.y, button_size, button_size}, GuiIconText(ICON_PLAYER_PREVIOUS, NULL));

        const char *play_pause_icon  = GuiIconText(ICON_PLAYER_PLAY, NULL);
        if (IsMusicStreamPlaying(played_song.music)) play_pause_icon = GuiIconText(ICON_PLAYER_PAUSE, NULL);
        if (GuiButton((Rectangle) {button_bounds.x+button_size, button_bounds.y, button_size, button_size}, play_pause_icon))
        {
            if (IsMusicStreamPlaying(played_song.music)) PauseMusicStream(played_song.music);
            else ResumeMusicStream(played_song.music);
        }

        GuiButton((Rectangle) {button_bounds.x+button_size+button_size, button_bounds.y, button_size, button_size}, GuiIconText(ICON_PLAYER_NEXT, NULL));
        GuiSetIconScale(1);
    }

    if (false) {
        const int defaultTextSize = GuiGetStyle(DEFAULT, TEXT_SIZE);
        GuiSetStyle(DEFAULT, TEXT_SIZE, 50);
        const int minutes = (int)(time/60)%100;
        const int sec = (int)time%60;
        const int ms = (int)(time*100) % 100;
        char text[10] = {0};
        sprintf(text, "%02d:%02d:%02d", minutes,sec,ms);
        Rectangle textBound = {chartFFTBound.x, chartFFTBound.y+chartFFTBound.height+padding, chartFFTBound.width, 50};
        GuiDrawText(text, textBound, TEXT_ALIGN_CENTER, GetColor(GuiGetStyle(LISTVIEW, TEXT_COLOR_NORMAL)));
        GuiSetStyle(DEFAULT, TEXT_SIZE, defaultTextSize);

        const int size = 40;
        Rectangle buttonBound = {textBound.x + textBound.width/2 - size/2, textBound.y + textBound.height + padding, size, size};

        // Pause / Resume button
        //--------------------------------------------------------------------
        if (state == RECORDING || state == PAUSE)
        {
            const char *icon = GuiIconText(ICON_PLAYER_PAUSE, NULL);
            if (state == PAUSE) icon = GuiIconText(ICON_PLAYER_PLAY, NULL);
            if (GuiButton((Rectangle){buttonBound.x - size - padding, buttonBound.y, buttonBound.width, buttonBound.height}, icon))
            {
                if (state == RECORDING) state = PAUSE;
                else if (state == PAUSE) state = RECORDING;
            }
        }
        //--------------------------------------------------------------------
        // Record / Reset button
        //--------------------------------------------------------------------
        const char *icon = GuiIconText(ICON_PLAYER_RECORD, NULL);
        if (state == RECORDING || state == PAUSE) icon = GuiIconText(ICON_OK_TICK, NULL);
        if (GuiButton(buttonBound, icon))
        {
            if (state == RECORDING)
            {
                if (is_first_record()) state = RECORDED;
                else state = RESET;
            }
            else if (state == IDLE)      state = RECORDING;
            else if (state == PAUSE)     state = RECORDING;
        }

    }
    //--------------------------------------------------------------------
}

Song load_song(char *path)
{
    static int curr_id = 0;
    Song song = {0};
    song.id = curr_id++;
    song.music = LoadMusicStream(path);

    char *filename = strrchr(path, '/');
    if (filename) filename++;
    else filename = path;
    sprintf(song.name, "%s", filename);

    song.volume = DEFAULT_SONG_VOLUME;

    const float time_length = GetMusicTimeLength(song.music);
    const int minutes = (int)(time_length/60)%100;
    const int sec = (int)time_length%60;
    sprintf(song.time_length_text, "%02d:%02d", minutes,sec);

    return song;
}

bool is_allowed_audio_path_extension(char *path)
{
    const char *ext = strrchr(path, '.');
    if (ext && strcmp(ext, ".wav") == 0) return true;
    return false;
}

int main() 
{
    signal(SIGINT, handle_sigint);
    InitWindow(SCREEN_WIDTH, SCREEN_HEIGHT, "Audio Maxxing");
    InitSDLAudio();
    InitAudioDevice();
    SetTargetFPS(60);

    pthread_t audio_player_thread;
    pthread_create(&audio_player_thread, NULL, &PlaySoundWithLoopback, NULL);
    pthread_detach(audio_player_thread);

    GuiLoadStyle("styles/amber.rgs");
    GuiSetStyle(DEFAULT, TEXT_SIZE, 20);
    GuiEnableTooltip();

    Texture2D giorno_texture = LoadTexture("assets/giorno1.png");

    float current_record_time_second = 0;
    int activeRecordedListIndex = -1;
    int recordedListScrollIndex = 0;
    while (!exit_window) 
    {
        exit_window = WindowShouldClose();

        // Music
        //--------------------------------------------------------------------
        UpdateMusicStream(played_song.music);
        if (IsKeyPressed(KEY_SPACE) && IsMusicValid(played_song.music))
        {
            if (IsMusicStreamPlaying(played_song.music)) PauseMusicStream(played_song.music);
            else ResumeMusicStream(played_song.music);
        }

        if (!is_first_record() && current_record_time_second <= 0) state = RECORDED;

        if (IsFileDropped())
        {
            FilePathList droppedFiles = LoadDroppedFiles();

            for (int i= 0; i < (int)droppedFiles.count; i++)
            {
                // printf("file_path: %s\n", droppedFiles.paths[i]);
                if (is_allowed_audio_path_extension(droppedFiles.paths[i]))
                {
                    Song song = load_song(droppedFiles.paths[i]);
                    append_song(song);
                }
            }

            UnloadDroppedFiles(droppedFiles);
        }

        switch (state) 
        {
            case IDLE:
                break;

            case RECORDING:
                if (!start_mic_recording()) 
                {
                    // TODO(wesly): Handle error, for now we just exit the program
                    exit_window = true;
                    break;
                }
                if (is_first_record()) current_record_time_second += GetFrameTime();
                else current_record_time_second -= GetFrameTime();
                break;

            case RECORDED:
                if (!stop_mic_recording())
                {
                    // TODO(wesly): Handle error, for now we just exit the program
                    exit_window = true;
                    break;
                }

                if (is_first_record()) base_record_time_second = current_record_time_second;
                else current_record_time_second = base_record_time_second;
                state = IDLE;
                break;
            case PAUSE:
                if (!pause_mic_recording()) 
                {
                    // TODO(wesly): Handle error, for now we just exit the program
                    exit_window = true;
                    break;
                }
                break;

            case RESET:
                is_recording = false;
                samples.length = 0;
                current_record_time_second = base_record_time_second;
                state = IDLE;
                break;

            case PLAYBACK:
                // TODO
                break;

            case PLAYING:
                // TODO
                break;
        }

        BeginDrawing();

        ClearBackground(GetColor(GuiGetStyle(DEFAULT, BACKGROUND_COLOR)));

        DrawRecordedList(&recordedListScrollIndex, &activeRecordedListIndex, &giorno_texture);

        DrawRecordMenu(current_record_time_second);

        EndDrawing();
    }

    if (IsMusicValid(played_song.music)) UnloadMusicStream(played_song.music);
    CloseAudioDevice();
    CloseWindow();

    return EXIT_SUCCESS;
}
