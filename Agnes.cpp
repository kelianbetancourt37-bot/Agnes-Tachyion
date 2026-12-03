// Agnes v2 - Bot de rol medieval para WhatsApp (Cloud API oficial) en C++17
//
// Novedades: menú interactivo, código de administrador que aparece en
// Termux al arrancar, y activar/desactivar el bot en grupos concretos.
//
// Compilar en Termux:
//   pkg install clang libcurl sqlite git imagemagick libwebp
//   git clone https://github.com/yhirose/cpp-httplib
//   git clone https://github.com/nlohmann/json
//   clang++ -std=c++17 agnes.cpp -I cpp-httplib -I json/single_include \
//       -lcurl -lsqlite3 -pthread -o agnes
//
// Variables de entorno:
//   export WA_TOKEN="token_de_acceso"
//   export WA_PHONE_ID="phone_number_id"
//   export WA_VERIFY="clave_para_verificar_el_webhook"
//   export APP_KEY="clave_para_la_app"      (opcional, protege /api)
//   export PORT=8080                        (opcional)
//   export DEBUG=1                          (opcional, imprime cada webhook)

#include <curl/curl.h>
#include <sqlite3.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <mutex>
#include <random>
#include <sstream>
#include <string>
#include <sys/stat.h>
#include <thread>
#include <vector>

#include "httplib.h"
#include <nlohmann/json.hpp>

using json = nlohmann::json;
using std::string;

// ───────────────────────── Configuración ─────────────────────────
static string env(const char* k, const char* def = "") {
    const char* v = std::getenv(k);
    return v ? v : def;
}
static const string TOKEN    = env("WA_TOKEN");
static const string PHONE_ID = env("WA_PHONE_ID");
static const string VERIFY   = env("WA_VERIFY");
static const string APP_KEY  = env("APP_KEY");
static const bool   DEBUG    = env("DEBUG") == "1";
static const string API      = "https://graph.facebook.com/v21.0/";

static std::mutex gMutex;       // protege base de datos y lógica del juego
static string gCodigoAdmin;     // código de vinculación del administrador

// ───────────────────────── Utilidades ─────────────────────────
static bool soloDigitos(const string& s) {
    return !s.empty() && std::all_of(s.begin(), s.end(), ::isdigit);
}

// Solo letras/números ASCII (seguro para pasar a ImageMagick)
static string limpiarNombre(const string& s) {
    string r;
    for (unsigned char c : s)
        if (std::isalnum(c) && c < 128 && r.size() < 16) r += c;
    return r;
}

static bool existe(const string& ruta) {
    struct stat st;
    return stat(ruta.c_str(), &st) == 0;
}
static long tamano(const string& ruta) {
    struct stat st;
    return stat(ruta.c_str(), &st) == 0 ? (long)st.st_size : -1;
}

static int tirar(int caras) {
    static std::mt19937 rng{std::random_device{}()};
    return std::uniform_int_distribution<>(1, caras)(rng);
}

static string generarCodigo() {
    string c;
    for (int i = 0; i < 8; i++) c += "ABCDEFGHJKLMNPQRSTUVWXYZ23456789"[tirar(32) - 1];
    return c.substr(0, 4) + "-" + c.substr(4);
}

// ───────────────────────── HTTP (libcurl) ─────────────────────────
static size_t cbString(char* p, size_t s, size_t n, void* u) {
    static_cast<string*>(u)->append(p, s * n);
    return s * n;
}
static size_t cbFile(char* p, size_t s, size_t n, void* u) {
    return fwrite(p, s, n, static_cast<FILE*>(u));
}

static string httpPostJson(const string& url, const json& body) {
    string out, data = body.dump();
    CURL* c = curl_easy_init();
    curl_slist* h = nullptr;
    h = curl_slist_append(h, ("Authorization: Bearer " + TOKEN).c_str());
    h = curl_slist_append(h, "Content-Type: application/json");
    curl_easy_setopt(c, CURLOPT_URL, url.c_str());
    curl_easy_setopt(c, CURLOPT_HTTPHEADER, h);
    curl_easy_setopt(c, CURLOPT_POSTFIELDS, data.c_str());
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, cbString);
    curl_easy_setopt(c, CURLOPT_WRITEDATA, &out);
    curl_easy_perform(c);
    curl_slist_free_all(h);
    curl_easy_cleanup(c);
    if (DEBUG) std::cerr << "[POST] " << out << "\n";
    return out;
}

static string httpGet(const string& url) {
    string out;
    CURL* c = curl_easy_init();
    curl_slist* h = nullptr;
    h = curl_slist_append(h, ("Authorization: Bearer " + TOKEN).c_str());
    curl_easy_setopt(c, CURLOPT_URL, url.c_str());
    curl_easy_setopt(c, CURLOPT_HTTPHEADER, h);
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, cbString);
    curl_easy_setopt(c, CURLOPT_WRITEDATA, &out);
    curl_easy_perform(c);
    curl_slist_free_all(h);
    curl_easy_cleanup(c);
    return out;
}

static bool descargar(const string& url, const string& ruta) {
    FILE* f = fopen(ruta.c_str(), "wb");
    if (!f) return false;
    CURL* c = curl_easy_init();
    curl_slist* h = nullptr;
    h = curl_slist_append(h, ("Authorization: Bearer " + TOKEN).c_str());
    curl_easy_setopt(c, CURLOPT_URL, url.c_str());
    curl_easy_setopt(c, CURLOPT_HTTPHEADER, h);
    curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, cbFile);
    curl_easy_setopt(c, CURLOPT_WRITEDATA, f);
    CURLcode rc = curl_easy_perform(c);
    curl_slist_free_all(h);
    curl_easy_cleanup(c);
    fclose(f);
    return rc == CURLE_OK && tamano(ruta) > 0;
}

// ───────────────────────── WhatsApp API: envío ─────────────────────────
static json cuerpoBase(const string& to, bool grupo, const string& tipo) {
    return json{{"messaging_product", "whatsapp"},
                {"recipient_type", grupo ? "group" : "individual"},
                {"to", to},
                {"type", tipo}};
}

static void enviarTexto(const string& to, bool grupo, const string& texto) {
    json b = cuerpoBase(to, grupo, "text");
    b["text"] = {{"body", texto}};
    httpPostJson(API + PHONE_ID + "/messages", b);
}

// Hasta 3 botones (solo chats privados)
static void enviarBotones(const string& to, const string& texto,
                          const std::vector<std::pair<string, string>>& bt) {
    json botones = json::array();
    for (auto& [id, titulo] : bt)
        botones.push_back({{"type", "reply"}, {"reply", {{"id", id}, {"title", titulo}}}});
    json b = cuerpoBase(to, false, "interactive");
    b["interactive"] = {{"type", "button"},
                        {"body", {{"text", texto}}},
                        {"action", {{"buttons", botones}}}};
    httpPostJson(API + PHONE_ID + "/messages", b);
}

// tipo: "image" o "sticker"
static void enviarMedia(const string& to, bool grupo, const string& tipo, const string& id,
                        const string& caption = "") {
    json obj = {{"id", id}};
    if (!caption.empty() && tipo == "image") obj["caption"] = caption;
    json b = cuerpoBase(to, grupo, tipo);
    b[tipo] = obj;
    httpPostJson(API + PHONE_ID + "/messages", b);
}

static bool descargarMedia(const string& mediaId, const string& ruta) {
    if (!soloDigitos(mediaId)) return false;
    json info = json::parse(httpGet(API + mediaId), nullptr, false);
    if (info.is_discarded() || !info.contains("url")) return false;
    return descargar(info["url"].get<string>(), ruta);
}

static string subirMedia(const string& ruta, const string& mime) {
    string out;
    CURL* c = curl_easy_init();
    curl_slist* h = nullptr;
    h = curl_slist_append(h, ("Authorization: Bearer " + TOKEN).c_str());
    curl_mime* form = curl_mime_init(c);

    curl_mimepart* p = curl_mime_addpart(form);
    curl_mime_name(p, "messaging_product");
    curl_mime_data(p, "whatsapp", CURL_ZERO_TERMINATED);

    p = curl_mime_addpart(form);
    curl_mime_name(p, "type");
    curl_mime_data(p, mime.c_str(), CURL_ZERO_TERMINATED);

    p = curl_mime_addpart(form);
    curl_mime_name(p, "file");
    curl_mime_filedata(p, ruta.c_str());
    curl_mime_type(p, mime.c_str());

    string url = API + PHONE_ID + "/media";
    curl_easy_setopt(c, CURLOPT_URL, url.c_str());
    curl_easy_setopt(c, CURLOPT_HTTPHEADER, h);
    curl_easy_setopt(c, CURLOPT_MIMEPOST, form);
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, cbString);
    curl_easy_setopt(c, CURLOPT_WRITEDATA, &out);
    curl_easy_perform(c);
    curl_mime_free(form);
    curl_slist_free_all(h);
    curl_easy_cleanup(c);

    json r = json::parse(out, nullptr, false);
    if (r.is_discarded() || !r.contains("id")) {
        std::cerr << "Error al subir media: " << out << "\n";
        return "";
    }
    return r["id"].get<string>();
}

// ───────────────────────── Base de datos ─────────────────────────
static sqlite3* db = nullptr;

struct Jugador {
    string num, nombre;
    int hp = 30, hpMax = 30, fuerza = 5, nivel = 1, xp = 0;
    int xpSiguiente() const { return nivel * 50; }
};

static void initDb() {
    if (sqlite3_open("agnes.db", &db) != SQLITE_OK) {
        std::cerr << "No se pudo abrir la base de datos\n";
        std::exit(1);
    }
    const char* sql =
        "CREATE TABLE IF NOT EXISTS jugadores("
        " num TEXT PRIMARY KEY, nombre TEXT, hp INT, hpmax INT,"
        " fuerza INT, nivel INT, xp INT);"
        "CREATE TABLE IF NOT EXISTS admins(num TEXT PRIMARY KEY);"
        "CREATE TABLE IF NOT EXISTS grupos_off(gid TEXT PRIMARY KEY);";
    sqlite3_exec(db, sql, nullptr, nullptr, nullptr);
}

// Ejecuta una sentencia con un parámetro de texto; devuelve nº de filas afectadas
static int sqlUno(const char* sql, const string& a) {
    sqlite3_stmt* st;
    sqlite3_prepare_v2(db, sql, -1, &st, nullptr);
    sqlite3_bind_text(st, 1, a.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_step(st);
    sqlite3_finalize(st);
    return sqlite3_changes(db);
}

static bool sqlExiste(const char* sql, const string& a) {
    sqlite3_stmt* st;
    sqlite3_prepare_v2(db, sql, -1, &st, nullptr);
    sqlite3_bind_text(st, 1, a.c_str(), -1, SQLITE_TRANSIENT);
    bool ok = sqlite3_step(st) == SQLITE_ROW;
    sqlite3_finalize(st);
    return ok;
}

static bool hayAdmins() {
    sqlite3_stmt* st;
    sqlite3_prepare_v2(db, "SELECT 1 FROM admins LIMIT 1", -1, &st, nullptr);
    bool ok = sqlite3_step(st) == SQLITE_ROW;
    sqlite3_finalize(st);
    return ok;
}
static bool esAdmin(const string& n) { return sqlExiste("SELECT 1 FROM admins WHERE num=?", n); }
static void addAdmin(const string& n) { sqlUno("INSERT OR IGNORE INTO admins(num) VALUES(?)", n); }

static bool grupoApagado(const string& g) {
    return sqlExiste("SELECT 1 FROM grupos_off WHERE gid=?", g);
}
static void apagarGrupo(const string& g) {
    sqlUno("INSERT OR IGNORE INTO grupos_off(gid) VALUES(?)", g);
}
static bool encenderGrupo(const string& g) {
    return sqlUno("DELETE FROM grupos_off WHERE gid=?", g) > 0;
}
static string listarApagados() {
    string r;
    sqlite3_stmt* st;
    sqlite3_prepare_v2(db, "SELECT gid FROM grupos_off", -1, &st, nullptr);
    while (sqlite3_step(st) == SQLITE_ROW)
        r += "• " + string(reinterpret_cast<const char*>(sqlite3_column_text(st, 0))) + "\n";
    sqlite3_finalize(st);
    return r;
}

static bool cargar(const string& num, Jugador& j) {
    sqlite3_stmt* st;
    sqlite3_prepare_v2(db,
        "SELECT nombre,hp,hpmax,fuerza,nivel,xp FROM jugadores WHERE num=?",
        -1, &st, nullptr);
    sqlite3_bind_text(st, 1, num.c_str(), -1, SQLITE_TRANSIENT);
    bool ok = sqlite3_step(st) == SQLITE_ROW;
    if (ok) {
        j.num = num;
        j.nombre = reinterpret_cast<const char*>(sqlite3_column_text(st, 0));
        j.hp = sqlite3_column_int(st, 1);
        j.hpMax = sqlite3_column_int(st, 2);
        j.fuerza = sqlite3_column_int(st, 3);
        j.nivel = sqlite3_column_int(st, 4);
        j.xp = sqlite3_column_int(st, 5);
    }
    sqlite3_finalize(st);
    return ok;
}

static void guardar(const Jugador& j) {
    sqlite3_stmt* st;
    sqlite3_prepare_v2(db,
        "INSERT OR REPLACE INTO jugadores(num,nombre,hp,hpmax,fuerza,nivel,xp)"
        " VALUES(?,?,?,?,?,?,?)",
        -1, &st, nullptr);
    sqlite3_bind_text(st, 1, j.num.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(st, 2, j.nombre.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int(st, 3, j.hp);
    sqlite3_bind_int(st, 4, j.hpMax);
    sqlite3_bind_int(st, 5, j.fuerza);
    sqlite3_bind_int(st, 6, j.nivel);
    sqlite3_bind_int(st, 7, j.xp);
    sqlite3_step(st);
    sqlite3_finalize(st);
}

// ───────────────────────── Juego ─────────────────────────
struct Monstruo { string nombre; int hp, dano, xp; };

static const std::vector<Monstruo> bestiario = {
    {"Goblin", 8, 2, 10},     {"Orco", 18, 4, 25},
    {"Esqueleto", 12, 3, 18}, {"Troll", 30, 6, 50},
    {"Lobo huargo", 14, 3, 20}};

static string explorar(Jugador& j) {
    if (j.hp <= 0) j.hp = 1;
    Monstruo m = bestiario[tirar((int)bestiario.size()) - 1];
    string r = "🗡️ Entras a la mazmorra y aparece un " + m.nombre + "!\n";

    while (m.hp > 0 && j.hp > 0) {
        m.hp -= tirar(6) + j.fuerza;
        if (m.hp > 0) j.hp -= m.dano;
    }

    if (j.hp <= 0) {
        j.hp = std::max(1, j.hpMax / 2);
        return r + "💀 Caíste... Agnes te revive con la mitad de tu vida.";
    }

    j.xp += m.xp;
    r += "⚔️ Venciste al " + m.nombre + " (+" + std::to_string(m.xp) + " XP)\n";
    r += "❤️ Te quedan " + std::to_string(j.hp) + "/" + std::to_string(j.hpMax) + " HP";

    while (j.xp >= j.xpSiguiente()) {
        j.xp -= j.xpSiguiente();
        j.nivel++;
        j.hpMax += 5;
        j.hp = j.hpMax;
        j.fuerza++;
        r += "\n🎉 ¡Subes al nivel " + std::to_string(j.nivel) + "!";
    }
    return r;
}

static string textoPerfil(const Jugador& j) {
    return "🛡️ " + j.nombre + "\nNivel " + std::to_string(j.nivel) +
           "\n❤️ HP " + std::to_string(j.hp) + "/" + std::to_string(j.hpMax) +
           "\n💪 Fuerza " + std::to_string(j.fuerza) +
           "\n✨ XP " + std::to_string(j.xp) + "/" + std::to_string(j.xpSiguiente());
}

// ───────────────────────── Imágenes (ImageMagick) ─────────────────────────
static void asegurarCarpetas() {
    mkdir("fotos", 0755);
    mkdir("tmp", 0755);
}

static string crearTarjeta(const Jugador& j) {
    string foto = "fotos/" + j.num + ".jpg";
    string avatar = "tmp/" + j.num + "_avatar.png";
    string tarjeta = "tmp/" + j.num + "_perfil.png";

    std::system("magick -size 200x200 xc:none -fill white "
                "-draw \"circle 100,100 100,0\" tmp/mask.png");

    if (existe(foto)) {
        std::system(("magick " + foto + " -resize 200x200^ -gravity center "
                     "-extent 200x200 tmp/mask.png -alpha off -compose copy_opacity "
                     "-composite " + avatar).c_str());
    } else {
        std::system(("magick -size 200x200 xc:'#6b5a3a' tmp/mask.png -alpha off "
                     "-compose copy_opacity -composite " + avatar).c_str());
    }

    string cmd =
        "magick -size 600x300 xc:'#2b1d0e' " + avatar + " -geometry +30+50 -composite "
        "-fill gold -pointsize 30 -annotate +260+90 '" + j.nombre + "  Nv " +
        std::to_string(j.nivel) + "' "
        "-fill white -pointsize 24 -annotate +260+140 'HP " + std::to_string(j.hp) + "/" +
        std::to_string(j.hpMax) + "' "
        "-annotate +260+180 'Fuerza " + std::to_string(j.fuerza) + "' "
        "-annotate +260+220 'XP " + std::to_string(j.xp) + "/" +
        std::to_string(j.xpSiguiente()) + "' " + tarjeta;
    std::system(cmd.c_str());
    return tarjeta;
}

static bool crearSticker(const string& entrada, const string& salida) {
    for (int calidad : {80, 60, 40, 25}) {
        string cmd = "magick " + entrada + " -resize 512x512 -background none "
                     "-gravity center -extent 512x512 -quality " +
                     std::to_string(calidad) + " " + salida;
        if (std::system(cmd.c_str()) != 0) return false;
        long t = tamano(salida);
        if (t > 0 && t <= 100 * 1024) return true;
    }
    return false;
}

// ───────────────────────── Textos de ayuda ─────────────────────────
static const char* AYUDA =
    "*AGNES BOT*\n"
    "Creador: Jasper  |  Prefijo: `.`\n"
    "\n"
    "*Economía y RPG*\n"
    "`.trabajar`  Gana monedas\n"
    "`.daily`  Recompensa diaria\n"
    "`.cofre`  Cofre sorpresa\n"
    "`.mercado`  Mercado Jasper\n"
    "`.crimen`  Arriésgate por dinero\n"
    "`.apostar`  Apuesta\n"
    "`.banco`  Estado de cuenta\n"
    "`.depositar` `.retirar`  Banco\n"
    "`.inventario`  Tus objetos\n"
    "\n"
    "*Perfil*\n"
    "`.perfil`  Tarjeta de presentación\n"
    "`.level`  Tu nivel actual\n"
    "`.levelup`  Subir de nivel\n"
    "`.setname`  Cambiar nombre\n"
    "`.setgene`  Género\n"
    "`.setage`  Edad\n"
    "`.setbirth`  Fecha de nacimiento\n"
    "`.setdesc`  Biografía\n"
    "\n"
    "*Descargas*\n"
    "`.descargar`  Enlace general\n"
    "`.mediafire` `.mega`  Archivos\n"
    "`.facebook` `.instagram`  Redes\n"
    "`.tiktok` `.youtube`  Videos\n"
    "`.imagen`  Buscar imágenes\n"
    "`.pin`  Pinterest\n"
    "\n"
    "*Interacciones* (en mantenimiento)\n"
    "`.saludar` `.beso` `.abrazo`\n"
    "`.golpe` `.kill` `.caricia` `.correr`\n"
    "\n"
    "*Grupos*\n"
    "`.welcome`  Bienvenida on/off\n"
    "`.reglas`  Normas del grupo\n"
    "\n"
    "*Aventura*\n"
    "`.crear`  Crea tu héroe\n"
    "`.explorar`  Mazmorra y combate\n"
    "`.descansar`  Recupera vida\n"
    "`.tirar`  Dado de 20\n"
    "`.foto`  Avatar (con imagen)\n"
    "`.sticker`  Sticker (con imagen)\n"
    "\n"
    "*Admin*\n"
    "`.adminmenu`  Panel exclusivo";

static const char* AYUDA_ADMIN =
    "\n\n👑 *Administración*\n"
    ".bot off - Apaga a Agnes en este grupo\n"
    ".bot on - La enciende de nuevo\n"
    ".grupos - Lista los grupos apagados (en privado)\n"
    ".apagar <id_grupo> - Apaga un grupo (en privado)\n"
    ".encender <id_grupo> - Enciende un grupo (en privado)\n"
    ".addadmin <numero> - Añade otro administrador";

// ───────────────────────── Manejo de mensajes ─────────────────────────
static void manejarMensaje(const json& m) {
    string from = m.value("from", "");
    string grupoId = m.value("group_id", "");  // presente si el mensaje viene de un grupo
    bool esGrupo = !grupoId.empty();
    string dest = esGrupo ? grupoId : from;
    if (!soloDigitos(from)) return;

    string texto, mediaId;
    string tipo = m.value("type", "");
    if (tipo == "text" && m.contains("text")) {
        texto = m["text"].value("body", "");
    } else if (tipo == "image" && m.contains("image")) {
        texto = m["image"].value("caption", "");
        mediaId = m["image"].value("id", "");
    } else if (tipo == "interactive" && m.contains("interactive")) {
        const json& i = m["interactive"];
        if (i.contains("list_reply")) texto = i["list_reply"].value("id", "");
        else if (i.contains("button_reply")) texto = i["button_reply"].value("id", "");
    } else {
        return;
    }

    std::istringstream ss(texto);
    string cmd;
    ss >> cmd;
    std::transform(cmd.begin(), cmd.end(), cmd.begin(), ::tolower);
    if (!cmd.empty() && cmd[0] == '/') cmd[0] = '.';  // "/" y "." funcionan igual

    std::lock_guard<std::mutex> lock(gMutex);

    auto decir = [&](const string& t) { enviarTexto(dest, esGrupo, t); };

    // ── Vinculación del administrador con el código que aparece en Termux ──
    if (cmd == ".admin") {
        string codigo;
        ss >> codigo;
        std::transform(codigo.begin(), codigo.end(), codigo.begin(), ::toupper);
        if (!gCodigoAdmin.empty() && codigo == gCodigoAdmin) {
            addAdmin(from);
            gCodigoAdmin.clear();
            std::cout << "✅ Administrador vinculado: " << from << "\n";
            decir("👑 Quedaste vinculado como administrador de Agnes.\n" + string(AYUDA_ADMIN));
        } else {
            decir("Código inválido o ya utilizado.");
        }
        return;
    }

    bool admin = esAdmin(from);

    // ── Control de grupos ──
    if (cmd == ".bot") {
        string arg;
        ss >> arg;
        if (!esGrupo) {
            decir("Usa .bot on o .bot off dentro del grupo. En privado puedes usar .grupos, .apagar y .encender.");
            return;
        }
        if (!admin) {
            decir("Solo los administradores de Agnes pueden hacer eso.");
            return;
        }
        if (arg == "off") {
            decir("😴 Agnes se retira de este grupo. Usa .bot on para llamarla de vuelta.");
        } else if (arg == "on") {
            encenderGrupo(grupoId);
            decir("🍺 ¡Agnes ha vuelto a la posada!");
        } else {
            decir(string("Agnes está ") + (grupoApagado(grupoId) ? "apagada" : "encendida") +
                  " en este grupo. Usa .bot on o .bot off.");
        }
        return;
    }

    // Si el grupo está apagado, ignorar todo lo demás
    if (esGrupo && grupoApagado(grupoId)) return;

    // Comandos de administración en privado
    if (!esGrupo && admin) {
        if (cmd == ".grupos") {
            string l = listarApagados();
            decir(l.empty() ? "No hay grupos apagados." : "Grupos apagados:\n" + l);
            return;
        }
        if (cmd == ".apagar" || cmd == ".encender") {
            string gid;
            ss >> gid;
            if (gid.empty()) { decir("Uso: " + cmd + " <id_grupo>"); return; }
            if (cmd == ".apagar") { apagarGrupo(gid); decir("Grupo apagado."); }
            else decir(encenderGrupo(gid) ? "Grupo encendido." : "Ese grupo no estaba apagado.");
            return;
        }
        if (cmd == ".addadmin") {
            string n;
            ss >> n;
            if (!soloDigitos(n)) { decir("Uso: .addadmin <numero> (solo dígitos, con código de país)"); return; }
            addAdmin(n);
            decir("Administrador añadido: " + n);
            return;
        }
    }

    if (cmd == ".adminmenu") {
        decir(admin ? string(AYUDA_ADMIN).substr(2) : "Este panel es solo para administradores.");
        return;
    }

    // ── Menú y ayuda ──
    if (cmd == "menu" || cmd == ".menu" || cmd == "hola" || cmd == ".start") {
        decir(AYUDA);
        return;
    }
    if (cmd == ".ayuda") {
        decir(string(AYUDA) + (admin ? AYUDA_ADMIN : ""));
        return;
    }
    if (cmd.empty() || cmd[0] != '.') return;

    static const std::vector<string> pendientes = {
        ".trabajar", ".daily", ".cofre", ".mercado", ".crimen", ".apostar", ".banco",
        ".depositar", ".retirar", ".inventario", ".levelup", ".setgene", ".setage",
        ".setbirth", ".setdesc", ".descargar", ".mediafire", ".mega", ".facebook",
        ".instagram", ".tiktok", ".youtube", ".imagen", ".pin", ".saludar", ".beso",
        ".abrazo", ".golpe", ".kill", ".caricia", ".correr", ".welcome", ".reglas"};
    if (std::find(pendientes.begin(), pendientes.end(), cmd) != pendientes.end()) {
        decir("🚧 `" + cmd + "` aún está en desarrollo.");
        return;
    }

    if (cmd == ".tirar") {
        decir("🎲 Sacaste " + std::to_string(tirar(20)));
        return;
    }

    if (cmd == ".sticker") {
        if (mediaId.empty()) {
            decir("Envía una imagen y escribe .sticker en el pie de foto.");
            return;
        }
        string in = "tmp/" + from + "_in", out = "tmp/" + from + "_sticker.webp";
        if (!descargarMedia(mediaId, in)) { decir("No pude descargar la imagen."); return; }
        if (!crearSticker(in, out)) { decir("No pude crear el sticker. Prueba con otra imagen."); return; }
        string id = subirMedia(out, "image/webp");
        if (id.empty()) decir("Error al subir el sticker.");
        else enviarMedia(dest, esGrupo, "sticker", id);
        return;
    }

    if (cmd == ".crear") {
        string nombre;
        ss >> nombre;
        nombre = limpiarNombre(nombre);
        if (nombre.empty()) {
            decir("Usa: .crear <nombre> (solo letras y números)");
            return;
        }
        Jugador j;
        j.num = from;
        j.nombre = nombre;
        guardar(j);
        decir("⚔️ Bienvenido, " + nombre + "!\nEscribe .explorar para tu primera batalla o .menu.");
        return;
    }

    Jugador j;
    if (!cargar(from, j)) {
        decir("Aún no tienes héroe. Usa .crear <nombre>.");
        return;
    }

    if (cmd == ".explorar") {
        string r = explorar(j);
        guardar(j);
        if (esGrupo)
            decir(r);
        else
            enviarBotones(from, r, {{".explorar", "⚔️ Otra vez"},
                                    {".descansar", "🍺 Descansar"},
                                    {".perfil", "📜 Perfil"}});
    } else if (cmd == ".level") {
        decir("📈 Nivel " + std::to_string(j.nivel) + "  |  XP " + std::to_string(j.xp) +
              "/" + std::to_string(j.xpSiguiente()));
    } else if (cmd == ".setname") {
        string n;
        ss >> n;
        n = limpiarNombre(n);
        if (n.empty()) {
            decir("Uso: .setname <nombre> (solo letras y números)");
        } else {
            j.nombre = n;
            guardar(j);
            decir("✏️ Ahora te llamas " + n + ".");
        }
    } else if (cmd == ".descansar") {
        j.hp = j.hpMax;
        guardar(j);
        decir("🍺 Descansas en la posada de Agnes. HP restaurado.");
    } else if (cmd == ".foto") {
        if (mediaId.empty()) {
            decir("Envía una imagen y escribe .foto en el pie de foto.");
            return;
        }
        if (descargarMedia(mediaId, "fotos/" + from + ".jpg"))
            decir("📸 Avatar guardado. Míralo con .perfil.");
        else
            decir("No pude descargar la imagen.");
    } else if (cmd == ".perfil") {
        string ruta = crearTarjeta(j);
        string id = existe(ruta) ? subirMedia(ruta, "image/png") : "";
        if (id.empty()) decir(textoPerfil(j));
        else enviarMedia(dest, esGrupo, "image", id, textoPerfil(j));
    } else {
        decir(AYUDA);
    }
}

static void procesarPayload(const json& p) {
    try {
        for (const auto& entry : p.value("entry", json::array()))
            for (const auto& change : entry.value("changes", json::array())) {
                const json& v = change.value("value", json::object());
                for (const auto& msg : v.value("messages", json::array()))
                    manejarMensaje(msg);
            }
    } catch (const std::exception& e) {
        std::cerr << "Error procesando payload: " << e.what() << "\n";
    }
}

// ───────────────────────── Servidor ─────────────────────────
int main() {
    if (TOKEN.empty() || PHONE_ID.empty() || VERIFY.empty()) {
        std::cerr << "Faltan variables: WA_TOKEN, WA_PHONE_ID, WA_VERIFY\n";
        return 1;
    }
    curl_global_init(CURL_GLOBAL_ALL);
    asegurarCarpetas();
    initDb();

    int port = std::atoi(env("PORT", "8080").c_str());

    std::cout << "\n=====================================\n"
              << "   🏰 AGNES - Bot de rol medieval\n"
              << "=====================================\n"
              << "Servidor en el puerto " << port << "\n"
              << "Webhook: https://TU-TUNEL/webhook\n";

    if (!hayAdmins()) {
        gCodigoAdmin = generarCodigo();
        std::cout << "\n🔑 CÓDIGO DE VINCULACIÓN DE ADMINISTRADOR:\n\n"
                  << "        " << gCodigoAdmin << "\n\n"
                  << "Envía a Agnes por WhatsApp:  .admin " << gCodigoAdmin << "\n"
                  << "(Solo sirve una vez; te convierte en administrador.)\n";
    } else {
        std::cout << "\n👑 Ya hay un administrador vinculado.\n";
    }
    std::cout << "=====================================\n\n";

    httplib::Server svr;

    // Verificación del webhook (Meta)
    svr.Get("/webhook", [](const httplib::Request& req, httplib::Response& res) {
        if (req.get_param_value("hub.mode") == "subscribe" &&
            req.get_param_value("hub.verify_token") == VERIFY) {
            res.set_content(req.get_param_value("hub.challenge"), "text/plain");
        } else {
            res.status = 403;
        }
    });

    // Mensajes entrantes: responder 200 rápido y procesar en otro hilo
    svr.Post("/webhook", [](const httplib::Request& req, httplib::Response& res) {
        res.set_content("ok", "text/plain");
        if (DEBUG) std::cerr << "[WEBHOOK] " << req.body << "\n";
        json p = json::parse(req.body, nullptr, false);
        if (p.is_discarded()) return;
        std::thread([p] { procesarPayload(p); }).detach();
    });

    // API para la app: GET /api/jugador/<numero>  (cabecera X-API-Key)
    svr.Get(R"(/api/jugador/(\d+))", [](const httplib::Request& req, httplib::Response& res) {
        if (APP_KEY.empty() || req.get_header_value("X-API-Key") != APP_KEY) {
            res.status = 401;
            return;
        }
        std::lock_guard<std::mutex> lock(gMutex);
        Jugador j;
        if (!cargar(req.matches[1], j)) {
            res.status = 404;
            return;
        }
        json o = {{"nombre", j.nombre}, {"nivel", j.nivel}, {"hp", j.hp},
                  {"hpMax", j.hpMax},   {"fuerza", j.fuerza}, {"xp", j.xp},
                  {"xpSiguiente", j.xpSiguiente()}};
        res.set_content(o.dump(), "application/json");
    });

    svr.listen("0.0.0.0", port);
    return 0;
}
      