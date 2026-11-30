/* Checks the CIR ink-level parser against a reply captured from a real MP560. */
#include "../src/mp560status.h"
int main(void)
{
  const char *reply =
    "<ivec:operation>GetStatusResponse</ivec:operation><cijn:ReadData>BST:00;PID:00,00,00;CHD:CL;"
    "LVR:GAL,AT;MID:3438E2;CTK:PBK,SET,/,M,SET,/,Y,SET,/,BK,SET,/,C,SET;"
    "CIR:PBK=040,M=100,Y=100,BK=100,C=100;DJS:NO;DBS:NO;DWS:NO;DOC:4,00,NO;</cijn:ReadData></cmd>";
  int lv[MP560_NTANKS];
  if (!mp560_parse_cir(reply, lv)) { puts("FAIL status: no CIR"); return 1; }
  int want[MP560_NTANKS] = { 40, 100, 100, 100, 100 };   /* PBK BK C M Y */
  for (int i = 0; i < MP560_NTANKS; i++)
    if (lv[i] != want[i]) { printf("FAIL status: %s=%d want %d\n", mp560_tanks[i].code, lv[i], want[i]); return 1; }
  int lv2[MP560_NTANKS];
  mp560_parse_cir("CIR:PBK=010,BK=/,C=000;", lv2);
  if (lv2[0] != 10 || lv2[1] != -1 || lv2[2] != 0 || lv2[3] != -1) { puts("FAIL status: partial CIR"); return 1; }
  puts("PASS ink level parser");
  return 0;
}
