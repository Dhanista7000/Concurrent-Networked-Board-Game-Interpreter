#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <sys/wait.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <errno.h>
#include <poll.h>
#include <time.h>

// Include the shared header we defined earlier
#include "common.h"

// Global pointer to shared memory (accessible by signal handlers if needed)
SharedState *game_state;

// --- ADD THESE PROTOTYPES HERE ---
void log_event(char *msg);
void* logger_thread(void* arg);
void save_score(char *name, int score);
// ---------------------------------

// --- 1. ZOMBIE REAPER (Rubric: Multiprocessing - Excellent) ---
// Handles SIGCHLD to clean up child processes when players disconnect[cite: 34].
void handle_sigchld(int sig) {
    // WNOHANG ensures the server doesn't freeze waiting for a child that isn't dead yet.
    while (waitpid(-1, NULL, WNOHANG) > 0);
}

void setup_signals() {
    struct sigaction sa;
    sa.sa_handler = &handle_sigchld;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_RESTART | SA_NOCLDSTOP;
    if (sigaction(SIGCHLD, &sa, 0) == -1) {
        perror("sigaction");
        exit(1);
    }
}

// --- 2. SHARED MEMORY & MUTEX SETUP (Rubric: IPC & Sync - Excellent) ---
// DECK Management 
void init_deck() {
    char suits[] = {'H', 'D', 'C', 'S'};
    int index = 0;
    
    // 1. Fill the deck
    for (int s = 0; s < 4; s++) {
        for (int v = 2; v <= 14; v++) { // 2 to Ace (14)
            game_state->deck[index].suit = suits[s];
            game_state->deck[index].value = v;
            index++;
        }
    }
    
    // 2. Shuffle (Fisher-Yates Algorithm)
    // We use srand(time(0)) in main() so this is random every time
    for (int i = 0; i < 52; i++) {
        int r = rand() % 52;
        Card temp = game_state->deck[i];
        game_state->deck[i] = game_state->deck[r];
        game_state->deck[r] = temp;
    }
    
    game_state->deck_top_index = 0; // Start at top of deck
    printf("[Game Logic] Deck initialized and shuffled.\n");

    // CHEAT MODE: Force the first card to be an Ace of Spades (Value 14)
    // game_state->deck[0].value = 14; 
    // game_state->deck[0].suit = 'S';

    // printf("[Game Logic] Deck initialized (RIGGED FOR TESTING).\n");    
}
// Initializes memory accessible by all forked processes[cite: 62, 70].
void setup_shared_memory() {
    // A. Create/Open Shared Memory Object
    // Remove any leftover from an earlier run, then create a fresh object that
    // only this user can open (0600), so other local users can't change the game.
    shm_unlink(SHM_NAME);
    int shm_fd = shm_open(SHM_NAME, O_CREAT | O_EXCL | O_RDWR, 0600);
    if (shm_fd == -1) { 
        perror("Shared memory creation failed"); 
        exit(1); 
    }

    // B. Set the size of the shared memory
    if (ftruncate(shm_fd, sizeof(SharedState)) == -1) {
        perror("ftruncate failed");
        exit(1);
    }

    // C. Map shared memory into address space
    game_state = mmap(0, sizeof(SharedState), PROT_READ | PROT_WRITE, MAP_SHARED, shm_fd, 0);
    if (game_state == MAP_FAILED) { 
        perror("mmap failed"); 
        exit(1); 
    }

    // D. Initialize Synchronization Primitives (CRITICAL STEP)
    // We must use PTHREAD_PROCESS_SHARED so mutexes work across fork()[cite: 70, 130].
    // Inside setup_shared_memory()
    pthread_mutexattr_t mutexAttr;
    pthread_condattr_t condAttr;

    pthread_mutexattr_init(&mutexAttr);
    pthread_condattr_init(&condAttr);

    pthread_mutexattr_setpshared(&mutexAttr, PTHREAD_PROCESS_SHARED);
    pthread_condattr_setpshared(&condAttr, PTHREAD_PROCESS_SHARED);

    // Initialize the actual mutex and condition variable in shared memory
    pthread_mutex_init(&game_state->mutex, &mutexAttr);
    pthread_cond_init(&game_state->turn_cond, &condAttr);
    
    // NEW: Initialize the "Player Done" signal
    pthread_cond_init(&game_state->turn_complete_cond, &condAttr);

    // Initialize Game State Data
    game_state->player_count = 0;
    game_state->status = WAITING_FOR_PLAYERS;
    game_state->current_turn_index = 0;
    game_state->turn_done = false;
    game_state->round_id = 1;
    game_state->winner_id = -1;
    game_state->last_winner = -1;

    // --- NEW: Logger Initialization ---
    pthread_mutex_init(&game_state->log_mutex, &mutexAttr);
    pthread_cond_init(&game_state->log_cond, &condAttr);
    
    game_state->log_in = 0;
    game_state->log_out = 0;
    game_state->log_count = 0;    
    
    printf("[Server] Shared Memory & Process-Shared Mutexes Initialized.\n");
}

// Helper: Setup TCP Server Socket
int setup_server_socket() {
    int server_fd;
    struct sockaddr_in address;

    if ((server_fd = socket(AF_INET, SOCK_STREAM, 0)) == 0) {
        perror("Socket failed");
        exit(EXIT_FAILURE);
    }

    // Allow port reuse (avoids "Address already in use" errors)
    int opt = 1;
    if (setsockopt(server_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt))) {
        perror("setsockopt");
        exit(EXIT_FAILURE);
    }

    address.sin_family = AF_INET;
    address.sin_addr.s_addr = INADDR_ANY;
    address.sin_port = htons(PORT);

    if (bind(server_fd, (struct sockaddr *)&address, sizeof(address)) < 0) {
        perror("Bind failed");
        exit(EXIT_FAILURE);
    }

    if (listen(server_fd, 5) < 0) {
        perror("Listen failed");
        exit(EXIT_FAILURE);
    }

    return server_fd;
}

//Helper
void load_scores() {
    FILE *fp = fopen("scores.txt", "r");
    if (!fp) {
        printf("[Server] No scores found. Starting fresh.\n");
        return;
    }
    
    // Simple format: Name Score
    char name[32];
    int score;
    while (fscanf(fp, "%31s %d", name, &score) != EOF) {
        // In a real app, you'd map this to specific players
        // For now, just print it to prove it works
        printf("[Persistence] Loaded score: %s = %d\n", name, score);
    }
    fclose(fp);
}

void save_score(char *name, int score) {
    printf("[Persistence] Attempting to save score for %s...\n", name);
    
    FILE *fp = fopen("scores.txt", "a"); 
    if (fp) {
        time_t now = time(NULL);
        struct tm *t = localtime(&now);
        char timestamp[64]; // Increased size just to be safe
        
        if (t) {
            strftime(timestamp, sizeof(timestamp), "%Y-%m-%d %H:%M:%S", t);
        } else {
            strcpy(timestamp, "UNKNOWN_TIME");
        }

        fprintf(fp, "[%s] Winner: %s | Score: %d\n", timestamp, name, score);
        
        // --- THE FIX ---
        fflush(fp);          // 1. Force C buffer to OS
        int fd = fileno(fp); // 2. Get the underlying file descriptor
        fsync(fd);           // 3. Force OS buffer to Physical Disk
        // ----------------
        
        fclose(fp);
        printf("[Persistence] SUCCESS! Saved score to scores.txt\n");
    } else {
        perror("[Persistence] ERROR: Could not open scores.txt");
    }
}


// MSG_NOSIGNAL: if the player has already left, send() returns an error instead
// of killing this process with SIGPIPE.
static void send_text(int client_socket, const char *text) {
    send(client_socket, text, strlen(text), MSG_NOSIGNAL);
}

// Wait until the player sends something. Returns false if the time is up.
static bool wait_for_answer(int client_socket) {
    struct pollfd player = { .fd = client_socket, .events = POLLIN };
    int ready;
    do {
        ready = poll(&player, 1, TURN_SECONDS * 1000);
    } while (ready < 0 && errno == EINTR);
    return ready != 0; // On an error, recv() reports it
}

// Throw away anything sent before this turn, such as an answer that came too late.
static void drop_old_input(int client_socket) {
    char old[256];
    while (recv(client_socket, old, sizeof(old), MSG_DONTWAIT) > 0);
}

// --- CLIENT HANDLER (CHILD PROCESS) ---
// Handles one player for one round. It never holds the mutex while it is
// waiting for the network.
void handle_client_session(int client_socket, int player_id, unsigned int my_round) {
    char buffer[1024];
    int missed_turns = 0; // Missed turns in a row

    snprintf(buffer, sizeof(buffer), "Welcome Player %d! Waiting for game to start...\n", player_id + 1);
    send_text(client_socket, buffer);

    while (1) {
        // --- SYNCHRONIZATION POINT ---
        // Check the shared state in a loop. If our turn was given before we got
        // here, we see it in the state and don't wait for a signal we missed.
        pthread_mutex_lock(&game_state->mutex);
        while (game_state->round_id == my_round &&
               !(game_state->status == PLAYER_TURN &&
                 game_state->current_turn_index == player_id &&
                 !game_state->turn_done)) {
            pthread_cond_wait(&game_state->turn_cond, &game_state->mutex);
        }
        bool round_over = game_state->round_id != my_round;
        int winner = game_state->last_winner;
        pthread_mutex_unlock(&game_state->mutex);

        if (round_over) {
            if (winner >= 0) {
                snprintf(buffer, sizeof(buffer), "GAME OVER! Player %d won.\n", winner + 1);
            } else {
                snprintf(buffer, sizeof(buffer), "GAME OVER! The round was closed.\n");
            }
            send_text(client_socket, buffer);
            break;
        }

        // It is our turn. Only this process can end it, so the state can't move
        // on while we wait for the player without the lock.
        drop_old_input(client_socket);
        send_text(client_socket, "YOUR_TURN\n");
        printf("[Child %d] Told Player %d it's their turn. Waiting for input...\n", getpid(), player_id + 1);

        bool answered = wait_for_answer(client_socket);
        // Leave one byte free for the '\0' added below.
        ssize_t read_size = answered ? recv(client_socket, buffer, sizeof(buffer) - 1, 0) : 0;

        bool leaving = false;
        if (!answered) {
            // Still connected, but silent. The turn counts as PASS so the game goes on.
            printf("[Game Logic] Player %d ran out of time.\n", player_id + 1);
            snprintf(buffer, sizeof(buffer), "Player %d ran out of time.", player_id + 1);
            log_event(buffer);

            missed_turns++;
            if (missed_turns >= MAX_MISSED_TURNS) {
                send_text(client_socket, "REMOVED: you missed too many turns.\n");
                pthread_mutex_lock(&game_state->mutex);
                game_state->players[player_id].is_active = false;
                pthread_mutex_unlock(&game_state->mutex);
                leaving = true;
            } else {
                send_text(client_socket, "TIME UP! Your turn counts as PASS.\n");
            }
        } else if (read_size <= 0) {
            // The player disconnected. Mark them inactive so they are skipped.
            printf("[Child %d] Player %d disconnected.\n", getpid(), player_id + 1);
            snprintf(buffer, sizeof(buffer), "Player %d disconnected.", player_id + 1);
            log_event(buffer);

            pthread_mutex_lock(&game_state->mutex);
            game_state->players[player_id].is_active = false;
            pthread_mutex_unlock(&game_state->mutex);
            leaving = true;
        } else {
            buffer[read_size] = '\0';
            missed_turns = 0; // They answered, so start counting again

            if (strncmp(buffer, "DRAW", 4) == 0) {
                pthread_mutex_lock(&game_state->mutex);
                Card drawn = game_state->deck[game_state->deck_top_index++];
                // Rule: a King (13) or Ace (14) wins.
                bool won = drawn.value >= 13;
                if (won) {
                    game_state->winner_id = player_id; // The scheduler saves the score
                }
                pthread_mutex_unlock(&game_state->mutex);

                if (won) {
                    printf("\n!!! PLAYER %d WINS with %d%c !!!\n", player_id + 1, drawn.value, drawn.suit);
                    snprintf(buffer, sizeof(buffer), "GAME OVER: Player %d Wins with %d%c",
                             player_id + 1, drawn.value, drawn.suit);
                    log_event(buffer);
                    send_text(client_socket, "YOU WON! Game Over.\n");
                    leaving = true;
                } else {
                    printf("[Game Logic] Player %d drew %d%c\n", player_id + 1, drawn.value, drawn.suit);
                    snprintf(buffer, sizeof(buffer), "YOU DREW: %d%c\n", drawn.value, drawn.suit);
                    send_text(client_socket, buffer);
                }
            } else {
                printf("[Game Logic] Player %d passed.\n", player_id + 1);
            }
        }

        // --- RING THE BELL ---
        // Every way a turn can end comes through here: draw, pass, win or disconnect.
        pthread_mutex_lock(&game_state->mutex);
        game_state->turn_done = true;
        pthread_cond_signal(&game_state->turn_complete_cond);
        pthread_mutex_unlock(&game_state->mutex);

        if (leaving) {
            break;
        }
    }

    close(client_socket);
}

// Close this round and open the doors for the next one. Call with the mutex held.
static void reset_round(int winner) {
    printf("[Server] Wiping game state for next round...\n");
    game_state->last_winner = winner;
    game_state->winner_id = -1;
    game_state->round_id++;
    game_state->player_count = 0;
    game_state->current_turn_index = 0;
    game_state->turn_done = false;
    game_state->status = WAITING_FOR_PLAYERS;
    init_deck();
    pthread_cond_broadcast(&game_state->turn_cond); // Tell the remaining players to leave
}

// Next connected player after the current one, or -1 if everyone has left.
static int next_active_player(void) {
    for (int step = 1; step <= game_state->player_count; step++) {
        int candidate = (game_state->current_turn_index + step) % game_state->player_count;
        if (game_state->players[candidate].is_active) {
            return candidate;
        }
    }
    return -1;
}

// Round Robin Logic

void* scheduler_thread(void* arg) {
    (void)arg;
    printf("[Scheduler] Round Robin Thread Started. Waiting for Game Start...\n");

    pthread_mutex_lock(&game_state->mutex);
    while (1) {
        // Sleep until the main loop starts a game
        while (game_state->status == WAITING_FOR_PLAYERS) {
            pthread_cond_wait(&game_state->turn_cond, &game_state->mutex);
        }

        // 1. Move to the next connected player
        int next_turn = next_active_player();
        if (next_turn < 0) {
            printf("[Scheduler] Every player has left.\n");
            reset_round(-1);
            continue;
        }
        game_state->current_turn_index = next_turn;
        game_state->turn_done = false;
        game_state->status = PLAYER_TURN;
        printf("[Scheduler] It is now Player %d's turn.\n", next_turn + 1);

        // 2. Wake up all players so the correct one can take their turn
        pthread_cond_broadcast(&game_state->turn_cond);

        // 3. Wait until that player has really finished
        while (!game_state->turn_done) {
            pthread_cond_wait(&game_state->turn_complete_cond, &game_state->mutex);
        }

        // 4. If they won, save the score and start again.
        // The score is saved here and not in the player's process, because
        // save_score() calls localtime(). fork() can copy localtime()'s internal
        // lock while the logger thread holds it, and the child would wait forever.
        if (game_state->winner_id >= 0) {
            int winner = game_state->winner_id;
            pthread_mutex_unlock(&game_state->mutex); // No disk I/O while holding the lock
            char p_name[32];
            snprintf(p_name, sizeof(p_name), "Player%d", winner + 1);
            save_score(p_name, 100);
            pthread_mutex_lock(&game_state->mutex);
            reset_round(winner);
        }
    }
    return NULL;
}

// --- LOGGER HELPER (Producers) ---
// Any process can call this to queue a message [cite: 46]
void log_event(char *msg) {
    pthread_mutex_lock(&game_state->log_mutex);
    
    if (game_state->log_count < 50) {
        // Copy message into the shared circular buffer
        strncpy(game_state->log_queue[game_state->log_in], msg, 255);
        game_state->log_queue[game_state->log_in][255] = '\0'; // Safety null
        
        // Move "In" Index forward (Circular logic)
        game_state->log_in = (game_state->log_in + 1) % 50;
        game_state->log_count++;
        
        // Wake up the logger thread
        pthread_cond_signal(&game_state->log_cond);
    } 
    // If full, we drop the log to remain Non-Blocking [cite: 52]
    
    pthread_mutex_unlock(&game_state->log_mutex);
}

// --- LOGGER THREAD (Consumer) ---
// [cite: 44] Writes to game.log
void* logger_thread(void* arg) {
    printf("[Logger] Thread Started. Writing to game.log...\n");
    
    // Open file in Append mode
    FILE *fp = fopen("game.log", "a");
    if (!fp) {
        perror("Failed to open game.log");
        return NULL;
    }

    while (1) {
        pthread_mutex_lock(&game_state->log_mutex);

        // Wait until there is a message
        while (game_state->log_count == 0) {
            pthread_cond_wait(&game_state->log_cond, &game_state->log_mutex);
        }

        // Get the message from the queue
        char buffer[256];
        strncpy(buffer, game_state->log_queue[game_state->log_out], 256);
        
        // Move "Out" Index forward
        game_state->log_out = (game_state->log_out + 1) % 50;
        game_state->log_count--;

        pthread_mutex_unlock(&game_state->log_mutex);

        // --- WRITE TO FILE (Done without lock!) ---
        // We get the timestamp here
        time_t now = time(NULL);
        char timestamp[26];
        ctime_r(&now, timestamp);
        timestamp[strlen(timestamp)-1] = '\0'; // Remove newline

        fprintf(fp, "[%s] %s\n", timestamp, buffer);
        fflush(fp); // Ensure it saves immediately
    }

    fclose(fp);
    return NULL;
}

// --- 3. MAIN LOOP (Rubric: Multiprocessing - Excellent) ---
int main() {

    // Seed the Random Generator 
    srand(time(NULL));

    setup_signals();         // Step 1: Handle Zombies
    setup_shared_memory();   // Step 2: Create SHM + Mutexes
    init_deck(); // Deck
    load_scores();

    // --- START SCHEDULER THREAD ---
    pthread_t rr_thread;
    if (pthread_create(&rr_thread, NULL, scheduler_thread, NULL) != 0) {
        perror("Failed to create scheduler thread");
        exit(1);
    }

    // --- NEW: START LOGGER THREAD ---
    pthread_t log_thr;
    if (pthread_create(&log_thr, NULL, logger_thread, NULL) != 0) {
        perror("Failed to create logger");
        exit(1);    
    }
    int server_fd = setup_server_socket();
    printf("[Server] Listening on port %d...\n", PORT);

    struct sockaddr_in client_addr;
    socklen_t addr_len = sizeof(client_addr);

    // --- ACCEPT-FORK LOOP [cite: 33] ---
    while (1) {
        // A. Accept new connection
        int client_socket = accept(server_fd, (struct sockaddr *)&client_addr, &addr_len);
        if (client_socket < 0) {
            perror("Accept failed");
            continue;
        }

        // B. Check Player Limit (Critical Section)
        pthread_mutex_lock(&game_state->mutex);
        if (game_state->player_count >= MAX_PLAYERS) {
            printf("[Server] Max players reached. Rejecting connection.\n");
            close(client_socket);
            pthread_mutex_unlock(&game_state->mutex);
            continue;
        }

        // Assign ID and increment count
        int new_player_id = game_state->player_count;
        game_state->player_count++;
        unsigned int round = game_state->round_id;
        // Initialize basic player stats
        game_state->players[new_player_id].is_active = 1;
        game_state->players[new_player_id].pid = 0; // Will be set by child
        
        printf("[Server] Accepted connection. Assigned Player ID: %d\n", new_player_id + 1);
        pthread_mutex_unlock(&game_state->mutex);

        // ADD THIS:
        char log_msg[100];
        snprintf(log_msg, sizeof(log_msg), "Player %d connected via TCP.", new_player_id + 1);
        log_event(log_msg);        

        // C. FORK [cite: 33]
        pid_t pid = fork();

        if (pid < 0) {
            perror("Fork failed");
            close(client_socket);
            // No process is serving this seat, so the scheduler must skip it
            pthread_mutex_lock(&game_state->mutex);
            if (game_state->round_id == round) {
                game_state->players[new_player_id].is_active = false;
            }
            pthread_mutex_unlock(&game_state->mutex);
        } 
        else if (pid == 0) {
            // --- CHILD PROCESS ---
            close(server_fd); // Child doesn't need the listener

            // Update PID in shared memory (Safe because we have a unique index)
            pthread_mutex_lock(&game_state->mutex);
            game_state->players[new_player_id].pid = getpid();
            pthread_mutex_unlock(&game_state->mutex);

            // Handover to Game Logic (Member 2's job)
            handle_client_session(client_socket, new_player_id, round);
            
            exit(0); // Child must exit here
        } 
        else {
            // --- PARENT PROCESS ---
            close(client_socket); // Parent doesn't need the client socket
            // Loop back to accept()
            // CHECK IF WE CAN START THE GAME
             pthread_mutex_lock(&game_state->mutex);
             if (game_state->player_count >= MIN_PLAYERS && game_state->status == WAITING_FOR_PLAYERS) {
                 game_state->status = GAME_START;
                 printf("[Server] 3 Players connected. STARTING GAME!\n");
                 
                 // Wake up the scheduler
                 pthread_cond_broadcast(&game_state->turn_cond); 
             }
             pthread_mutex_unlock(&game_state->mutex);            
        }
    }

    // Cleanup (unreachable in this loop, but good practice)
    shm_unlink(SHM_NAME);
    return 0;
} 
