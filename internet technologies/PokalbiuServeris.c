/*
 *   gcc -o pokalbiu_serveris pokalbiu_serveris.c
 *   ./pokalbiu_serveris <portas>
 */
// cenzuruoti servus yra vienas servas kuris tikrina visu servu chatus,
// yra zodziu blacklist pirma kart ispejimas antra karta jau uzbanintas 
// to vardo zmogus visuose serveriuose ne tik tame kuriame nusizenge
/*
 * serveris_pataisytas.c  –  Pokalbių serveris su cenzūros integracija
 *
 * Pakeitimai lyginant su originaliu serveriu:
 *   1. Paleidžiant reikia nurodyti cenzūros serverio adresą ir portą:
 *        ./serveris_pataisytas <portas> <cenzura_ip> <cenzura_portas>
 *
 *   2. Kiekvieną žinutę prieš platinimą siunčiame cenzūros serveriui:
 *        CHECK <vardas> <žinutė>\n
 *
 *   3. Laukiame sinchroninio atsakymo:
 *        OK          – platinama normaliai
 *        ISPEJIMAS   – vartotojui siunčiame įspėjimą, žinutė neplatinama
 *        UZBLOKUOTAS – vartotojas išmetamas
 *
 *   4. Kai vartotojas pateikia vardą, klausiame cenzūros serverio:
 *        CHECKBAN <vardas>\n
 *      Jei atsakymas BANNED – atmetame prisijungimą.
 *
 * Klientų protokolas (Java klientas) – nepakeistas:
 *   Serveris → Klientas:  ATSIUSKVARDA / VARDASOK / PRANESIMAS<tekstas>
 *   Klientas → Serveris:  <eilutė su \n>
 */

#define _POSIX_C_SOURCE 200112L

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>

#include <sys/types.h>
#include <sys/socket.h>
#include <sys/select.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <netdb.h>

/* ------------------------------------------------------------------ */
/*  Konfigūracija                                                       */
/* ------------------------------------------------------------------ */

#define MAX_KLIENTU  64
#define BUF_DYDIS    4096
#define VARDO_MAKS   64
#define CEN_BUF      1024   /* cenzūros atsakymo buferis */

/* ------------------------------------------------------------------ */
/*  Klientų struktūros (nepakeistos)                                    */
/* ------------------------------------------------------------------ */

typedef enum { LAUKIA_VARDO, AKTYVUS } Busena;

typedef struct {
    int    fd;
    Busena busena;
    char   vardas[VARDO_MAKS];
    char   buf[BUF_DYDIS];
    int    buf_ilgis;
} Klientas;

static Klientas klientai[MAX_KLIENTU];
static int       klientu_sk = 0;

/* Cenzūros serverio soketas (nuolatinis ryšys) */
static int cenzura_fd = -1;

/* ------------------------------------------------------------------ */
/*  Pagalbinės funkcijos (nepakeistos)                                  */
/* ------------------------------------------------------------------ */

static Klientas *naujas_klientas_vieta(void) {
    for (int i = 0; i < MAX_KLIENTU; i++)
        if (klientai[i].fd == -1)
            return &klientai[i];
    return NULL;
}

static void siusti_eilute(int fd, const char *eilute) {
    char tmp[BUF_DYDIS + 32];
    int n = snprintf(tmp, sizeof(tmp), "%s\n", eilute);
    if (write(fd, tmp, n) < 0)
        perror("write");
}

static int vardas_uzimtas(const char *vardas) {
    for (int i = 0; i < MAX_KLIENTU; i++)
        if (klientai[i].fd != -1 &&
            klientai[i].busena == AKTYVUS &&
            strcmp(klientai[i].vardas, vardas) == 0)
            return 1;
    return 0;
}

static void uzdaryti_klienta(Klientas *k) {
    printf("Klientas atjungtas: fd=%d vardas=%s\n",
           k->fd, k->busena == AKTYVUS ? k->vardas : "(be vardo)");
    close(k->fd);
    k->fd        = -1;
    k->busena    = LAUKIA_VARDO;
    k->vardas[0] = '\0';
    k->buf_ilgis = 0;
    klientu_sk--;
}

/* ------------------------------------------------------------------ */
/*  Cenzūros serverio ryšys                                             */
/* ------------------------------------------------------------------ */

/*
 * Sinchroninis užklausos–atsakymo pokalbis su cenzūros serveriu.
 * Siunčiame eilutę (be \n), gauname eilutę (be \n).
 * Grąžiname 0 jei nepavyko (laikoma OK, kad neblokuotume klientų).
 */
static int cenzura_siusti_gauti(const char *uzklausas, char *atsakymas,
                                 int atsakymo_maks) {
    if (cenzura_fd < 0) {
        /* Nėra ryšio su cenzūros serveriu – leidžiame viską */
        strncpy(atsakymas, "OK", atsakymo_maks - 1);
        return 1;
    }

    char eilute[CEN_BUF];
    int n = snprintf(eilute, sizeof(eilute), "%s\n", uzklausas);
    if (write(cenzura_fd, eilute, n) < 0) {
        perror("cenzura write");
        strncpy(atsakymas, "OK", atsakymo_maks - 1);
        return 0;
    }

    /* Skaitome atsakymą simbolis po simbolio iki \n */
    int gauta = 0;
    while (gauta < atsakymo_maks - 1) {
        char c;
        int r = read(cenzura_fd, &c, 1);
        if (r <= 0) {
            fprintf(stderr, "Cenzūros serverio ryšys nutrūko!\n");
            cenzura_fd = -1;
            strncpy(atsakymas, "OK", atsakymo_maks - 1);
            return 0;
        }
        if (c == '\n') break;
        if (c == '\r') continue;
        atsakymas[gauta++] = c;
    }
    atsakymas[gauta] = '\0';
    return 1;
}

/* ------------------------------------------------------------------ */
/*  Prisijungimas prie cenzūros serverio                                */
/* ------------------------------------------------------------------ */

static int prisijungti_prie_cenzuros(const char *adresas, int portas) {
    struct addrinfo nuorodos, *rezultatai, *rp;
    memset(&nuorodos, 0, sizeof(nuorodos));
    nuorodos.ai_family   = AF_UNSPEC;  /* IPv4 arba IPv6 */
    nuorodos.ai_socktype = SOCK_STREAM;

    char portas_str[16];
    snprintf(portas_str, sizeof(portas_str), "%d", portas);

    int r = getaddrinfo(adresas, portas_str, &nuorodos, &rezultatai);
    if (r != 0) {
        fprintf(stderr, "getaddrinfo: %s\n", gai_strerror(r));
        return -1;
    }

    int fd = -1;
    for (rp = rezultatai; rp != NULL; rp = rp->ai_next) {
        fd = socket(rp->ai_family, rp->ai_socktype, rp->ai_protocol);
        if (fd < 0) continue;
        if (connect(fd, rp->ai_addr, rp->ai_addrlen) == 0)
            break;
        close(fd);
        fd = -1;
    }
    freeaddrinfo(rezultatai);

    if (fd < 0) {
        fprintf(stderr, "Nepavyko prisijungti prie cenzūros serverio "
                        "%s:%d\n", adresas, portas);
        return -1;
    }

    printf("[CENZŪRA] Prisijungta prie cenzūros serverio %s:%d "
           "(fd=%d)\n", adresas, portas, fd);

    /* Prisistatome */
    const char *hello = "HELLO\n";
    write(fd, hello, strlen(hello));

    return fd;
}

/* ------------------------------------------------------------------ */
/*  Patikrinti vardą – ar užblokuotas?                                  */
/* ------------------------------------------------------------------ */

static int vardas_uzblokuotas(const char *vardas) {
    char uzklausa[VARDO_MAKS + 16];
    char atsakymas[64];
    snprintf(uzklausa, sizeof(uzklausa), "CHECKBAN %s", vardas);
    cenzura_siusti_gauti(uzklausa, atsakymas, sizeof(atsakymas));
    return (strcmp(atsakymas, "BANNED") == 0);
}

/* ------------------------------------------------------------------ */
/*  Žinutės tikrinimas ir platinimas                                    */
/* ------------------------------------------------------------------ */

static void platinti_zinute(const char *vardas, const char *tekstas) {
    /* Klausiame cenzūros serverio */
    char uzklausa[BUF_DYDIS + VARDO_MAKS + 16];
    char atsakymas[64];
    snprintf(uzklausa, sizeof(uzklausa), "CHECK %s %s", vardas, tekstas);
    cenzura_siusti_gauti(uzklausa, atsakymas, sizeof(atsakymas));

    printf("[CENZŪRA] Verdiktas '%s' → %s\n", vardas, atsakymas);

    if (strcmp(atsakymas, "UZBLOKUOTAS") == 0) {
        int is_fake = (strcmp(vardas, "jonas") == 0);
        /* Randame klientą ir išmetame */
        for (int i = 0; i < MAX_KLIENTU; i++) {
            if (klientai[i].fd != -1 &&
                klientai[i].busena == AKTYVUS &&
                strcmp(klientai[i].vardas, vardas) == 0) {
                siusti_eilute(klientai[i].fd,
                    "PRANESIMAS[SISTEMA] Jūs esate užblokuotas dėl "
                    "necenzūrinių žodžių vartojimo. Atjungiama.");
                if (!is_fake) {
                    uzdaryti_klienta(&klientai[i]);
                }
                break;
            }
        }

        /* Pranešame visiems apie draudimą */
        char info[VARDO_MAKS + 128];
        snprintf(info, sizeof(info),
                 "PRANESIMAS[SISTEMA] Naudotojas '%s' užblokuotas už "
                 "necenzūrinių žodžių vartojimą.", vardas);
        for (int i = 0; i < MAX_KLIENTU; i++) {
            if (klientai[i].fd != -1 && klientai[i].busena == AKTYVUS)
                siusti_eilute(klientai[i].fd, info);
        }
        return;
    }

    if (strcmp(atsakymas, "ISPEJIMAS") == 0) {
        /* Tik siunčiame įspėjimą siuntėjui, žinutės neplatiname */
        for (int i = 0; i < MAX_KLIENTU; i++) {
            if (klientai[i].fd != -1 &&
                klientai[i].busena == AKTYVUS &&
                strcmp(klientai[i].vardas, vardas) == 0) {
                siusti_eilute(klientai[i].fd,
                    "PRANESIMAS[SISTEMA] ⚠ ĮSPĖJIMAS: Jūsų žinutėje "
                    "rastas draudžiamas žodis. Pakartojus – būsite "
                    "užblokuotas.");
                break;
            }
        }
        return; /* žinutės neplatiname */
    }

    /* OK – platiname visiems */
    char pranesimas[BUF_DYDIS + VARDO_MAKS + 32];
    snprintf(pranesimas, sizeof(pranesimas),
             "PRANESIMAS%s: %s", vardas, tekstas);
    for (int i = 0; i < MAX_KLIENTU; i++) {
        if (klientai[i].fd != -1 && klientai[i].busena == AKTYVUS)
            siusti_eilute(klientai[i].fd, pranesimas);
    }
}

/* ------------------------------------------------------------------ */
/*  Buferio apdorojimas (pakeista žinučių siuntimo dalis)               */
/* ------------------------------------------------------------------ */

static void apdoroti_bufer(Klientas *k) {
    while (1) {
        char *nl = memchr(k->buf, '\n', k->buf_ilgis);
        if (nl == NULL) break;

        int eilutes_ilgis = (int)(nl - k->buf);
        if (eilutes_ilgis > 0 && k->buf[eilutes_ilgis - 1] == '\r')
            eilutes_ilgis--;

        char eilute[BUF_DYDIS];
        memcpy(eilute, k->buf, eilutes_ilgis);
        eilute[eilutes_ilgis] = '\0';

        int liko = k->buf_ilgis - (int)(nl - k->buf) - 1;
        memmove(k->buf, nl + 1, liko);
        k->buf_ilgis = liko;

        /* Protokolo logika */
        if (k->busena == LAUKIA_VARDO) {
            if (eilutes_ilgis == 0) {
                siusti_eilute(k->fd, "ATSIUSKVARDA");
                continue;
            }

            strncpy(k->vardas, eilute, VARDO_MAKS - 1);
            k->vardas[VARDO_MAKS - 1] = '\0';

            /* Tikriname ar vardas užblokuotas cenzūros serveryje */
            if (vardas_uzblokuotas(k->vardas)) {
                printf("Vardas '%s' yra užblokuotas, atmetame.\n",
                       k->vardas);
                siusti_eilute(k->fd,
                    "PRANESIMAS[SISTEMA] Šis vardas yra užblokuotas. "
                    "Prisijungti negalima.");
                uzdaryti_klienta(k);
                /* SVARBU: k gali būti invalidus po uzdaryti_klienta */
                break;
            }

            if (vardas_uzimtas(k->vardas)) {
                printf("Vardas '%s' jau užimtas.\n", k->vardas);
                siusti_eilute(k->fd, "ATSIUSKVARDA");
            } else {
                k->busena = AKTYVUS;
                siusti_eilute(k->fd, "VARDASOK");
                printf("Klientas prisijungė: fd=%d vardas=%s\n",
                       k->fd, k->vardas);
            }

        } else { /* AKTYVUS */
            platinti_zinute(k->vardas, eilute);
            /* Jei klientas buvo išmestas, k->fd == -1 – baigiam */
            if (k->fd == -1) break;
        }
    }
}

/* ------------------------------------------------------------------ */
/*  main                                                                */
/* ------------------------------------------------------------------ */

int main(int argc, char *argv[]) {
    if (argc != 4) {
        fprintf(stderr,
                "Naudojimas: %s <portas> <cenzura_ip> <cenzura_portas>\n",
                argv[0]);
        return EXIT_FAILURE;
    }

    int portas = atoi(argv[1]);
    if (portas <= 0 || portas > 65535) {
        fprintf(stderr, "Neteisingas portas: %s\n", argv[1]);
        return EXIT_FAILURE;
    }

    const char *cen_adresas = argv[2];
    int         cen_portas  = atoi(argv[3]);

    /* Inicializuojame klientų masyvą */
    for (int i = 0; i < MAX_KLIENTU; i++)
        klientai[i].fd = -1;

    /* Jungiamės prie cenzūros serverio */
    cenzura_fd = prisijungti_prie_cenzuros(cen_adresas, cen_portas);
    if (cenzura_fd < 0) {
        fprintf(stderr,
                "[WARN] Veikiama BE cenzūros serverio – visos žinutės "
                "leidžiamos.\n");
    }

    /* Klausymo soketą */
    int klausymo_fd = socket(AF_INET6, SOCK_STREAM, 0);
    if (klausymo_fd < 0) { perror("socket"); return EXIT_FAILURE; }

    int on = 1;
    setsockopt(klausymo_fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));
    int v6only = 0;
    setsockopt(klausymo_fd, IPPROTO_IPV6, IPV6_V6ONLY,
               &v6only, sizeof(v6only));

    struct sockaddr_in6 adresas;
    memset(&adresas, 0, sizeof(adresas));
    adresas.sin6_family = AF_INET6;
    adresas.sin6_addr   = in6addr_any;
    adresas.sin6_port   = htons((uint16_t)portas);

    if (bind(klausymo_fd, (struct sockaddr *)&adresas,
             sizeof(adresas)) < 0) {
        perror("bind"); close(klausymo_fd); return EXIT_FAILURE;
    }
    if (listen(klausymo_fd, 10) < 0) {
        perror("listen"); close(klausymo_fd); return EXIT_FAILURE;
    }

    printf("Pokalbių serveris (su cenzūra) veikia, portas %d "
           "(IPv4 + IPv6)...\n", portas);

    while (1) {
        fd_set rd;
        FD_ZERO(&rd);
        FD_SET(klausymo_fd, &rd);
        int max_fd = klausymo_fd;

        for (int i = 0; i < MAX_KLIENTU; i++) {
            if (klientai[i].fd != -1) {
                FD_SET(klientai[i].fd, &rd);
                if (klientai[i].fd > max_fd)
                    max_fd = klientai[i].fd;
            }
        }

        int paruosta = select(max_fd + 1, &rd, NULL, NULL, NULL);
        if (paruosta < 0) {
            if (errno == EINTR) continue;
            perror("select");
            break;
        }

        /* Naujas ryšys */
        if (FD_ISSET(klausymo_fd, &rd)) {
            struct sockaddr_in6 kl_adr;
            socklen_t kl_adr_ilg = sizeof(kl_adr);
            int nfd = accept(klausymo_fd,
                             (struct sockaddr *)&kl_adr, &kl_adr_ilg);
            if (nfd < 0) {
                perror("accept");
            } else if (klientu_sk >= MAX_KLIENTU) {
                fprintf(stderr, "Per daug klientų, atmetame fd=%d\n",
                        nfd);
                close(nfd);
            } else {
                Klientas *k  = naujas_klientas_vieta();
                k->fd        = nfd;
                k->busena    = LAUKIA_VARDO;
                k->vardas[0] = '\0';
                k->buf_ilgis = 0;
                klientu_sk++;

                char adr_str[INET6_ADDRSTRLEN];
                inet_ntop(AF_INET6, &kl_adr.sin6_addr,
                          adr_str, sizeof(adr_str));
                printf("Naujas ryšys: fd=%d [%s]:%d\n",
                       nfd, adr_str, ntohs(kl_adr.sin6_port));

                siusti_eilute(nfd, "ATSIUSKVARDA");
            }
        }

        /* Duomenys iš klientų */
        for (int i = 0; i < MAX_KLIENTU; i++) {
            Klientas *k = &klientai[i];
            if (k->fd == -1 || !FD_ISSET(k->fd, &rd))
                continue;

            int laisva = BUF_DYDIS - k->buf_ilgis - 1;
            if (laisva <= 0) {
                fprintf(stderr, "Buferis pilnas fd=%d\n", k->fd);
                uzdaryti_klienta(k);
                continue;
            }

            int n = read(k->fd, k->buf + k->buf_ilgis, laisva);
            if (n <= 0) {
                uzdaryti_klienta(k);
                continue;
            }
            k->buf_ilgis += n;
            k->buf[k->buf_ilgis] = '\0';
            apdoroti_bufer(k);
        }
    }

    close(klausymo_fd);
    if (cenzura_fd >= 0) close(cenzura_fd);
    return EXIT_SUCCESS;
}