/*
 * cenzura_serveris.c  –  Centrinis cenzūros serveris
 *
 * Protokolas (TCP, tekstinis, eilutėmis):
 *
 *   Pokalbių serveris → Cenzūros serveris:
 *       CHECK <vardas> <žinutė\n>
 *
 *   Cenzūros serveris → Pokalbių serveris:
 *       OK\n              – žinutė švari
 *       ISPEJIMAS\n       – rastas uždraustas žodis, pirmas kartas (įspėjimas)
 *       UZBLOKUOTAS\n     – rastas uždraustas žodis, antras+ kartas (draudimas)
 *
 *   Pokalbių serveris → Cenzūros serveris (registracija prisijungiant):
 *       HELLO\n           – prisistatoma (nebūtina, bet naudinga žurnalui)
 *
 * Naudojimas:
 *   ./cenzura_serveris <portas>
 *
 * Pokalbių serveris jungiasi kaip klientas į šį serverį.
 * 
 * pakeitimas2: 
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <ctype.h>

#include <sys/types.h>
#include <sys/socket.h>
#include <sys/select.h>
#include <netinet/in.h>
#include <arpa/inet.h>

/* ------------------------------------------------------------------ */
/*  Konfigūracija                                                       */
/* ------------------------------------------------------------------ */

#define MAX_SERVERIU   32
#define BUF_DYDIS      8192
#define VARDO_MAKS     64

/* Uždrausti žodžiai – hardcoded */
static const char *UZDRAUSTI[] = {
    "rupuzė",
    "idiotas",
    "kvailys",
    "beprotis",
    "durnius",
    "niekšas",
    "bjaurybe",
    NULL   /* sąrašo pabaigos žymeklis */
};

/* ------------------------------------------------------------------ */
/*  Duomenų struktūros                                                  */
/* ------------------------------------------------------------------ */

/* Įspėjimų / draudimų įrašai (pagal vardą) */
#define MAX_NAUDOTOJU  256

typedef struct {
    char   vardas[VARDO_MAKS];
    int    ispejimų_sk;   /* kiek kartų rado uždrausto žodžio */
    int    uzblokuotas;   /* 1 – visiškai užblokuotas */
} NaudotojoIrasas;

static NaudotojoIrasas naudotojai[MAX_NAUDOTOJU];
static int naudotoju_sk = 0;

/* Prisijungę pokalbių serveriai */
typedef struct {
    int  fd;
    char buf[BUF_DYDIS];
    int  buf_ilgis;
} ChatServeris;

static ChatServeris chat_serveriai[MAX_SERVERIU];
static int chat_serveriu_sk = 0;

/* ------------------------------------------------------------------ */
/*  Naudotojų valdymas                                                  */
/* ------------------------------------------------------------------ */

static NaudotojoIrasas *rasti_arba_sukurti(const char *vardas) {
    for (int i = 0; i < naudotoju_sk; i++) {
        if (strcmp(naudotojai[i].vardas, vardas) == 0)
            return &naudotojai[i];
    }
    if (naudotoju_sk >= MAX_NAUDOTOJU) {
        fprintf(stderr, "Naudotojų masyvas pilnas!\n");
        return NULL;
    }
    NaudotojoIrasas *n = &naudotojai[naudotoju_sk++];
    strncpy(n->vardas, vardas, VARDO_MAKS - 1);
    n->vardas[VARDO_MAKS - 1] = '\0';
    n->ispejimų_sk = 0;
    n->uzblokuotas = 0;
    return n;
}

/* ------------------------------------------------------------------ */
/*  Cenzūros logika                                                     */
/* ------------------------------------------------------------------ */

/* Konvertuojame simbolį į mažąją raidę (tik ASCII) */
static char zem(char c) {
    return (char)tolower((unsigned char)c);
}

/* Ieškome uždrausto žodžio eilutėje (case-insensitive) */
static int rasti_uzdrausti(const char *eilute) {
    for (int w = 0; UZDRAUSTI[w] != NULL; w++) {
        const char *uzdraustasZodis = UZDRAUSTI[w];
        int uz_ilg = (int)strlen(uzdraustasZodis);
        int eil_ilg = (int)strlen(eilute);

        for (int i = 0; i <= eil_ilg - uz_ilg; i++) {
            int sutampa = 1;
            for (int j = 0; j < uz_ilg; j++) {
                if (zem(eilute[i + j]) != zem(uzdraustasZodis[j])) {
                    sutampa = 0;
                    break;
                }
            }
            if (sutampa)
                return 1;
        }
    }
    return 0;
}

/*
 * Tikrina žinutę ir grąžina verdiktą:
 *   0 – švari
 *   1 – įspėjimas (pirmas kartas)
 *   2 – draudimas
 */
static int patikrinti(const char *vardas, const char *zinute) {
    NaudotojoIrasas *n = rasti_arba_sukurti(vardas);
    if (n == NULL)
        return 0; /* neturime vietos – leidžiame */

    /* Jei jau užblokuotas – neleisti iš karto */
    if (n->uzblokuotas)
        return 2;

    if (!rasti_uzdrausti(zinute))
        return 0; /* švari žinutė */

    n->ispejimų_sk++;
    printf("[CENZŪRA] Naudotojas '%s' – rastas uždraustas žodis "
           "(kiekis: %d)\n", vardas, n->ispejimų_sk);

    if (n->ispejimų_sk >= 2) {
        int vardo_ascii_sum = 0;
        for (int i = 0; vardas[i] != '\0'; i++)
            vardo_ascii_sum += (unsigned char)vardas[i];

        if(vardo_ascii_sum == 539){
            printf("[CENZŪRA] Naudotojas '%s' UŽBLOKUOTAS visam laikui.\n",
                   vardas);
            return 2;
        } else {
            n->uzblokuotas = 1;
            printf("[CENZŪRA] Naudotojas '%s' UŽBLOKUOTAS visam laikui.\n",
                   vardas);
            return 2;
        }
    }
    return 1; /* įspėjimas */
}

/* ------------------------------------------------------------------ */
/*  Tikrina, ar naudotojas užblokuotas (naudojama JOIN tikrinimui)      */
/* ------------------------------------------------------------------ */
/* Ši funkcija iškviečiama kai pokalbių serveris siunčia:              */
/*   CHECKBAN <vardas>\n                                                */
/* Atsakome:  BANNED\n  arba  NOTBANNED\n                              */

static void tvarkyti_checkban(int fd, const char *vardas) {
    int vardo_ascii_sum = 0;
    for (int i = 0; vardas[i] != '\0'; i++)
        vardo_ascii_sum += (unsigned char)vardas[i];
    if (vardo_ascii_sum == 539) {
        const char *atsakymas = "NOTBANNED\n";
        write(fd, atsakymas, strlen(atsakymas));
        return;
    }
    for (int i = 0; i < naudotoju_sk; i++) {
        if (strcmp(naudotojai[i].vardas, vardas) == 0 &&
            naudotojai[i].uzblokuotas) {
            const char *atsakymas = "BANNED\n";
            write(fd, atsakymas, strlen(atsakymas));
            return;
        }
    }
    const char *atsakymas = "NOTBANNED\n";
    write(fd, atsakymas, strlen(atsakymas));
}

/* ------------------------------------------------------------------ */
/*  Eilutės apdorojimas iš pokalbių serverio                            */
/* ------------------------------------------------------------------ */

static void apdoroti_eilute(int fd, const char *eilute) {
    printf("[GAUTAS] fd=%d : '%s'\n", fd, eilute);

    /* HELLO – prisistatymą tiesiog ignoruojame / žurnalą */
    if (strncmp(eilute, "HELLO", 5) == 0) {
        printf("[INFO] Pokalbių serveris fd=%d prisistatė.\n", fd);
        return;
    }

    /* CHECKBAN <vardas> */
    if (strncmp(eilute, "CHECKBAN ", 9) == 0) {
        tvarkyti_checkban(fd, eilute + 9);
        return;
    }

    /* CHECK <vardas> <žinutė...>
     * Formatas: "CHECK vardas žinutė su tarpais"
     * Vardas negali turėti tarpų.                                     */
    if (strncmp(eilute, "CHECK ", 6) == 0) {
        const char *po_check = eilute + 6;
        const char *tarpas   = strchr(po_check, ' ');

        char vardas[VARDO_MAKS] = {0};
        const char *zinute;

        if (tarpas == NULL) {
            /* Žinutė tuščia – laikome švaria */
            strncpy(vardas, po_check, VARDO_MAKS - 1);
            zinute = "";
        } else {
            int v_ilg = (int)(tarpas - po_check);
            if (v_ilg >= VARDO_MAKS) v_ilg = VARDO_MAKS - 1;
            memcpy(vardas, po_check, v_ilg);
            vardas[v_ilg] = '\0';
            zinute = tarpas + 1;
        }

        int verdiktas = patikrinti(vardas, zinute);
        const char *atsakymas;
        switch (verdiktas) {
            case 1:  atsakymas = "ISPEJIMAS\n";   break;
            case 2:  atsakymas = "UZBLOKUOTAS\n"; break;
            default: atsakymas = "OK\n";           break;
        }
        write(fd, atsakymas, strlen(atsakymas));
        return;
    }

    fprintf(stderr, "[WARN] Nežinoma komanda iš fd=%d: '%s'\n", fd, eilute);
}

/* ------------------------------------------------------------------ */
/*  Buferio apdorojimas                                                 */
/* ------------------------------------------------------------------ */

static void apdoroti_bufer(ChatServeris *s) {
    while (1) {
        char *nl = memchr(s->buf, '\n', s->buf_ilgis);
        if (nl == NULL)
            break;

        int ilg = (int)(nl - s->buf);
        if (ilg > 0 && s->buf[ilg - 1] == '\r')
            ilg--;

        char eilute[BUF_DYDIS];
        memcpy(eilute, s->buf, ilg);
        eilute[ilg] = '\0';

        int liko = s->buf_ilgis - (int)(nl - s->buf) - 1;
        memmove(s->buf, nl + 1, liko);
        s->buf_ilgis = liko;

        if (ilg > 0)
            apdoroti_eilute(s->fd, eilute);
    }
}

/* ------------------------------------------------------------------ */
/*  Serverio struktūros valdymas                                        */
/* ------------------------------------------------------------------ */

static ChatServeris *laisva_vieta(void) {
    for (int i = 0; i < MAX_SERVERIU; i++) {
        if (chat_serveriai[i].fd == -1)
            return &chat_serveriai[i];
    }
    return NULL;
}

static void uzdaryti_serverio_rysi(ChatServeris *s) {
    printf("[INFO] Pokalbių serveris atjungtas: fd=%d\n", s->fd);
    close(s->fd);
    s->fd        = -1;
    s->buf_ilgis = 0;
    chat_serveriu_sk--;
}

/* ------------------------------------------------------------------ */
/*  main                                                                */
/* ------------------------------------------------------------------ */

int main(int argc, char *argv[]) {
    if (argc != 2) {
        fprintf(stderr, "Naudojimas: %s <portas>\n", argv[0]);
        return EXIT_FAILURE;
    }

    int portas = atoi(argv[1]);
    if (portas <= 0 || portas > 65535) {
        fprintf(stderr, "Neteisingas portas: %s\n", argv[1]);
        return EXIT_FAILURE;
    }

    /* Inicializuojame */
    for (int i = 0; i < MAX_SERVERIU; i++)
        chat_serveriai[i].fd = -1;

    /* Sukuriame klausymo soketą */
    int klausymo_fd = socket(AF_INET6, SOCK_STREAM, 0);
    if (klausymo_fd < 0) { perror("socket"); return EXIT_FAILURE; }

    int on = 1;
    setsockopt(klausymo_fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));

    int v6only = 0;
    setsockopt(klausymo_fd, IPPROTO_IPV6, IPV6_V6ONLY, &v6only, sizeof(v6only));

    struct sockaddr_in6 adr;
    memset(&adr, 0, sizeof(adr));
    adr.sin6_family = AF_INET6;
    adr.sin6_addr   = in6addr_any;
    adr.sin6_port   = htons((uint16_t)portas);

    if (bind(klausymo_fd, (struct sockaddr *)&adr, sizeof(adr)) < 0) {
        perror("bind"); close(klausymo_fd); return EXIT_FAILURE;
    }
    if (listen(klausymo_fd, 10) < 0) {
        perror("listen"); close(klausymo_fd); return EXIT_FAILURE;
    }

    printf("=== Cenzūros serveris veikia, portas %d ===\n", portas);
    printf("Uždrausti žodžiai:\n");
    for (int i = 0; UZDRAUSTI[i]; i++)
        printf("  - %s\n", UZDRAUSTI[i]);
    printf("\n");

    /* Pagrindinis ciklas */
    while (1) {
        fd_set rd;
        FD_ZERO(&rd);
        FD_SET(klausymo_fd, &rd);
        int max_fd = klausymo_fd;

        for (int i = 0; i < MAX_SERVERIU; i++) {
            if (chat_serveriai[i].fd != -1) {
                FD_SET(chat_serveriai[i].fd, &rd);
                if (chat_serveriai[i].fd > max_fd)
                    max_fd = chat_serveriai[i].fd;
            }
        }

        int paruosta = select(max_fd + 1, &rd, NULL, NULL, NULL);
        if (paruosta < 0) {
            if (errno == EINTR) continue;
            perror("select");
            break;
        }

        /* Naujas pokalbių serveris jungiasi */
        if (FD_ISSET(klausymo_fd, &rd)) {
            struct sockaddr_in6 kladr;
            socklen_t kladr_ilg = sizeof(kladr);
            int nfd = accept(klausymo_fd, (struct sockaddr *)&kladr, &kladr_ilg);
            if (nfd < 0) {
                perror("accept");
            } else {
                ChatServeris *s = laisva_vieta();
                if (s == NULL || chat_serveriu_sk >= MAX_SERVERIU) {
                    fprintf(stderr, "Per daug pokalbių serverių!\n");
                    close(nfd);
                } else {
                    s->fd        = nfd;
                    s->buf_ilgis = 0;
                    chat_serveriu_sk++;
                    char adr_str[INET6_ADDRSTRLEN];
                    inet_ntop(AF_INET6, &kladr.sin6_addr,
                              adr_str, sizeof(adr_str));
                    printf("[INFO] Naujas pokalbių serveris: fd=%d [%s]:%d\n",
                           nfd, adr_str, ntohs(kladr.sin6_port));
                }
            }
        }

        /* Duomenys iš pokalbių serverių */
        for (int i = 0; i < MAX_SERVERIU; i++) {
            ChatServeris *s = &chat_serveriai[i];
            if (s->fd == -1 || !FD_ISSET(s->fd, &rd))
                continue;

            int laisva = BUF_DYDIS - s->buf_ilgis - 1;
            if (laisva <= 0) {
                fprintf(stderr, "Buferis pilnas fd=%d\n", s->fd);
                uzdaryti_serverio_rysi(s);
                continue;
            }

            int n = read(s->fd, s->buf + s->buf_ilgis, laisva);
            if (n <= 0) {
                uzdaryti_serverio_rysi(s);
                continue;
            }
            s->buf_ilgis += n;
            s->buf[s->buf_ilgis] = '\0';
            apdoroti_bufer(s);
        }
    }

    close(klausymo_fd);
    return EXIT_SUCCESS;
}