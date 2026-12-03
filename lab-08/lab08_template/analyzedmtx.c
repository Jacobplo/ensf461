#include <sys/types.h>
#include <sys/wait.h>
#include <dirent.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <string.h>
#include <unistd.h>
#include <dmtx.h>
#include <wand/magick-wand.h>
#include <semaphore.h>
#include <stdio.h>
#include <stdlib.h>
#include <errno.h>
#include <limits.h>
#include <stdint.h>

#define TRUE 1
#define FALSE 0

// Used to store the file names and result messages
#define MAX_FNAME_LENGTH 256
#define MAX_MESSAGE_LENGTH 8000

// Data structure to store filename/message
// You may wish to modify this for your solution
typedef struct {
    char filename[MAX_FNAME_LENGTH];
    char message[MAX_MESSAGE_LENGTH];
    int claimed;   // Protected by the named semaphore
} filedata;

// FD and pointer for the shared memory object
int sharedfd = -1;
char* sharedmem = NULL;
int numfiles = 0;

// Use unique names so separate runs cannot interfere with one another.
static char shm_name[64];
static char sem_name[64];
static size_t shared_size;

static void cleanup_shared_memory(void) {
    if (sharedmem != NULL) {
        munmap(sharedmem, shared_size);
        sharedmem = NULL;
    }
    if (sharedfd != -1) {
        close(sharedfd);
        shm_unlink(shm_name);
        sharedfd = -1;
    }
}

static int is_png(const char* name) {
    size_t len = strlen(name);
    return len >= 4 && strcmp(name + len - 4, ".png") == 0;
}

// Generate a list of files in the directory
// Must create a shared memory object in the "sharedfd" global variable
// Must create a shared memory mapping in the "sharedmem" global variable
// Must set the "numfiles" global variable
// Must return TRUE on success, FALSE on failure
int generate_file_list(char* path) {
    DIR* dir = opendir(path);
    struct dirent* ent;
    numfiles = 0;
    if (dir == NULL) {
        perror("opendir");
        return FALSE;
    }

    while ((ent = readdir(dir)) != NULL) {
        if (is_png(ent->d_name)) {
            numfiles++;
        }
    }

    // Then, create a shared memory object, resize it to store the file list,
    // mmap it, and fill in the file list.
    // Allocate at least one slot so an empty directory is also supported.
    shared_size = sizeof(filedata) * (size_t)(numfiles == 0 ? 1 : numfiles);
    snprintf(shm_name, sizeof(shm_name), "/filelist_%ld", (long)getpid());
    sharedfd = shm_open(shm_name, O_CREAT | O_EXCL | O_RDWR, 0600);
    if (sharedfd < 0) {
        perror("shm_open");
        closedir(dir);
        return FALSE;
    }
    if (ftruncate(sharedfd, (off_t)shared_size) < 0) {
        perror("ftruncate");
        goto fail;
    }
    sharedmem = mmap(NULL, shared_size, PROT_READ | PROT_WRITE,
                     MAP_SHARED, sharedfd, 0);
    if (sharedmem == MAP_FAILED) {
        sharedmem = NULL;
        perror("mmap");
        goto fail;
    }

    // Copy over the files into the sharedmem array.
    filedata* filelist = (filedata*)sharedmem;
    rewinddir(dir);
    int i = 0;
    while ((ent = readdir(dir)) != NULL) {
        if (!is_png(ent->d_name)) {
            continue;
        }
        if (i >= numfiles) {
            fprintf(stderr, "Input directory changed during enumeration\n");
            goto fail;
        }
        int n = snprintf(filelist[i].filename, MAX_FNAME_LENGTH, "%s%s%s",
                         path, path[strlen(path) - 1] == '/' ? "" : "/",
                         ent->d_name);
        if (n < 0 || n >= MAX_FNAME_LENGTH) {
            fprintf(stderr, "File path too long: %s/%s\n", path, ent->d_name);
            goto fail;
        }
        filelist[i].message[0] = '\0';
        filelist[i].claimed = FALSE;
        i++;
    }
    if (i != numfiles) {
        fprintf(stderr, "Input directory changed during enumeration\n");
        goto fail;
    }
    closedir(dir);
    return TRUE;

fail:
    closedir(dir);
    cleanup_shared_memory();
    return FALSE;
}

// Keep track whether MagickWand was initialized
int initialized = 0;

// Initialize MagickWand
void initdmtx(void) {
    if (initialized) {
        return;
    }
    MagickWandGenesis();
    initialized = TRUE;
}

// Close MagickWand
void closedmtx(void) {
    if (!initialized) {
        return;
    }
    MagickWandTerminus();
    initialized = FALSE;
}

// Process an individual dmtx file and return the encoded message as a string.
// The caller must free the returned string.
char* scandmtx(char* filepath) {
    // These variables have the same purpose as in dmtxread.c.
    int width, height;
    unsigned char* pxl = NULL;
    MagickBooleanType success;
    DmtxImage* img = NULL;
    DmtxDecode* dec = NULL;
    DmtxRegion* reg = NULL;
    DmtxMessage* msg = NULL;
    char* result = NULL;
    MagickWand* wand;

    if (!initialized) {
        initdmtx();
    }
    wand = NewMagickWand();
    if (wand == NULL) {
        return NULL;
    }
    if (MagickReadImage(wand, filepath) == MagickFalse) {
        goto done;
    }

    size_t w = MagickGetImageWidth(wand);
    size_t h = MagickGetImageHeight(wand);
    if (w == 0 || h == 0 || w > INT_MAX || h > INT_MAX ||
        w > SIZE_MAX / 3 / h) {
        goto done;
    }
    width = (int)w;
    height = (int)h;
    pxl = malloc(3 * w * h);
    if (pxl == NULL) {
        goto done;
    }

    success = MagickExportImagePixels(wand, 0, 0, width, height,
                                      "RGB", CharPixel, pxl);
    if (success == MagickFalse) {
        goto done;
    }
    img = dmtxImageCreate(pxl, width, height, DmtxPack24bppRGB);
    if (img == NULL) {
        goto done;
    }

    // Create a decoder, find the Data Matrix region, and decode its message.
    dec = dmtxDecodeCreate(img, 1);
    if (dec == NULL) {
        goto done;
    }
    reg = dmtxRegionFindNext(dec, NULL);
    if (reg == NULL) {
        goto done;
    }
    msg = dmtxDecodeMatrixRegion(dec, reg, DmtxUndefined);
    if (msg == NULL) {
        goto done;
    }

    // Copy the decoded bytes before destroying the libdmtx message.
    size_t len = (size_t)msg->outputIdx;
    result = malloc(len + 1);
    if (result != NULL) {
        memcpy(result, msg->output, len);
        result[len] = '\0';
    }

    // Release resources on both success and failure.
done:
    if (msg != NULL) dmtxMessageDestroy(&msg);
    if (reg != NULL) dmtxRegionDestroy(&reg);
    if (dec != NULL) dmtxDecodeDestroy(&dec);
    if (img != NULL) dmtxImageDestroy(&img);
    free(pxl);
    DestroyMagickWand(wand);
    return result;
}

// Decode one file and store its message in the same shared filedata entry.
static int process_file(filedata* entry) {
    char* message = scandmtx(entry->filename);
    if (message == NULL) {
        fprintf(stderr, "Could not decode %s\n", entry->filename);
        return FALSE;
    }

    size_t len = strlen(message);
    // The output writer will add exactly one newline per decoded message.
    while (len > 0 && (message[len - 1] == '\n' || message[len - 1] == '\r')) {
        message[--len] = '\0';
    }
    if (len >= MAX_MESSAGE_LENGTH) {
        fprintf(stderr, "Decoded message too long: %s\n", entry->filename);
        free(message);
        return FALSE;
    }
    memcpy(entry->message, message, len + 1);
    free(message);
    return TRUE;
}

// Code for the Sequential Implementation
int generate_dmtx_seq(void) {
    filedata* filelist = (filedata*)sharedmem;
    int ok = TRUE;
    for (int i = 0; i < numfiles; i++) {
        // Get and save the message from each of the files in the dmtx folder.
        if (!process_file(&filelist[i])) {
            ok = FALSE;
        }
    }
    closedmtx();
    return ok;
}

// Each child reopens and maps the shared memory and opens the named semaphore.
static int child_worker(sem_t* parent_sem) {
    // Discard the inherited handles before explicitly reopening them.
    munmap(sharedmem, shared_size);
    close(sharedfd);
    sem_close(parent_sem);

    int fd = shm_open(shm_name, O_RDWR, 0);
    if (fd < 0) {
        perror("child shm_open");
        return FALSE;
    }
    filedata* filelist = mmap(NULL, shared_size, PROT_READ | PROT_WRITE,
                              MAP_SHARED, fd, 0);
    close(fd);
    if (filelist == MAP_FAILED) {
        perror("child mmap");
        return FALSE;
    }
    sem_t* sem = sem_open(sem_name, 0);
    if (sem == SEM_FAILED) {
        perror("child sem_open");
        munmap(filelist, shared_size);
        return FALSE;
    }

    int ok = TRUE;
    for (int i = 0; i < numfiles; i++) {
        // Only one process at a time may check and claim an entry.
        int rc;
        do {
            rc = sem_wait(sem);
        } while (rc == -1 && errno == EINTR);
        if (rc == -1) {
            perror("sem_wait");
            ok = FALSE;
            break;
        }

        int mine = !filelist[i].claimed;
        if (mine) {
            filelist[i].claimed = TRUE;
        }
        if (sem_post(sem) == -1) {
            perror("sem_post");
            ok = FALSE;
            break;
        }

        // Decode outside the critical section: other children can work at
        // the same time. Only the claiming child writes this message slot.
        if (mine && !process_file(&filelist[i])) {
            ok = FALSE;
        }
    }

    closedmtx();
    sem_close(sem);
    munmap(filelist, shared_size);
    return ok;
}

// Code for the Parallel Implementation
int generate_dmtx_par(int numprocesses) {
    snprintf(sem_name, sizeof(sem_name), "/dmtx_sem_%ld", (long)getpid());
    sem_t* sem = sem_open(sem_name, O_CREAT | O_EXCL, 0600, 1);
    if (sem == SEM_FAILED) {
        perror("sem_open");
        return FALSE;
    }

    int started = 0;
    int ok = TRUE;
    for (int i = 0; i < numprocesses; i++) {
        pid_t pid = fork();
        if (pid == -1) {
            perror("fork");
            ok = FALSE;
            break;
        }
        if (pid == 0) {
            int success = child_worker(sem);
            _exit(success ? EXIT_SUCCESS : EXIT_FAILURE);
        }
        started++;
    }

    // The parent waits until all children finish before saving the results.
    for (int i = 0; i < started; i++) {
        int status;
        pid_t pid;
        do {
            pid = waitpid(-1, &status, 0);
        } while (pid == -1 && errno == EINTR);
        if (pid == -1) {
            perror("waitpid");
            ok = FALSE;
            break;
        }
        if (!WIFEXITED(status) || WEXITSTATUS(status) != EXIT_SUCCESS) {
            ok = FALSE;
        }
    }

    sem_close(sem);
    sem_unlink(sem_name);
    closedmtx();
    return ok;
}

int main(int argc, char** argv) {
    if (argc != 4) {
        printf("Usage: %s <#processes> <folder> <output file>\n", argv[0]);
        return EXIT_FAILURE;
    }

    char* end;
    errno = 0;
    long count = strtol(argv[1], &end, 10);
    if (errno != 0 || end == argv[1] || *end != '\0' ||
        count < 0 || count > INT_MAX) {
        fprintf(stderr, "Number of processes must be a nonnegative integer\n");
        return EXIT_FAILURE;
    }
    int numprocesses = (int)count;

    // Build list of DMTX files in the directory.
    // Note, any PNG file will be considered a DMTX code.
    if (!generate_file_list(argv[2])) {
        return EXIT_FAILURE;
    }

    int result;
    if (numprocesses == 0) {
        result = generate_dmtx_seq();
    } else {
        result = generate_dmtx_par(numprocesses);
    }
    if (!result) {
        cleanup_shared_memory();
        return EXIT_FAILURE;
    }

    // Write the results to the output file, one decoded message per line.
    FILE* fp = fopen(argv[3], "w");
    if (fp == NULL) {
        perror("fopen");
        cleanup_shared_memory();
        return EXIT_FAILURE;
    }
    filedata* filelist = (filedata*)sharedmem;
    for (int i = 0; i < numfiles; i++) {
        if (fprintf(fp, "%s\n", filelist[i].message) < 0) {
            result = FALSE;
            break;
        }
    }
    if (fclose(fp) == EOF) {
        result = FALSE;
    }
    cleanup_shared_memory();
    return result ? EXIT_SUCCESS : EXIT_FAILURE;
}
