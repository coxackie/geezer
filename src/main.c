#include "application.h"
#include "identity.h"
#include <curl/curl.h>
#include <string.h>

int main(int argc, char **argv)
{
    /* Version inspection needs neither a display nor an account. Initialize
     * networking before the application can start any background workers. */
    if (argc == 2 && !strcmp(argv[1], "--version")) {
        g_print("Geezer %s\n", GEEZER_VERSION);
        return 0;
    }
    if (curl_global_init(CURL_GLOBAL_DEFAULT) != CURLE_OK) {
        g_printerr("geezer: Cannot initialize network support.\n");
        return 1;
    }
    GeezerApplication *application = geezer_application_new(FALSE);
    int status = g_application_run(G_APPLICATION(application), argc, argv);
    if (geezer_application_failed(application)) status = 1;
    g_object_unref(application);
    /* Pending cancelled worker operations may still be unwinding at process
     * exit. Do not tear down libcurl's process-wide state underneath them. */
    return status;
}
