// Deja "a prueba" un firmware recien actualizado hasta que confirmarFirmware() lo da por
// bueno. Tiene que estar en un .c: en el .ino el nucleo de Arduino no lo encuentra.
#include <stdbool.h>

bool verifyRollbackLater(void) { return true; }
