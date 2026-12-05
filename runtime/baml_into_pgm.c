/*
 * baml_into_pgm.c - Standalone *PGM entry wrapper (APULLIN1/BAMLINTO)
 *
 * Allows any RPG program to write:
 *   data-into myDs %data(raw : 'case=any countprefix=num_')
 *                  %parser('APULLIN1/BAMLINTO' : BAML_SCHEMA_...);
 * even without binding BAMLRT *SRVPGM!
 */

#pragma datamodel(P128)
#include "/QSYS.LIB/QOAR.LIB/H.FILE/QRNDTAINTO.MBR"
#pragma datamodel(pop)

void BAML_DTAINTO(QrnDiParm_T *parm);

int main(int argc, char *argv[])
{
    if (argc >= 2 && argv[1] != 0) {
        BAML_DTAINTO((QrnDiParm_T *)argv[1]);
    }
    return 0;
}
