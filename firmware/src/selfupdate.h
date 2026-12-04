// The Link's own firmware, brought up to date from the project's page. See selfupdate.cpp.
#pragma once
#include <Arduino.h>

void update_check();                            // ask the project's page which version is the newest
void update_install();                          // download it and write it; update_done() turns true when it is in
bool update_done();                             // written and checked: restart into it
// {"state":"idle|checking|downloading|done|failed","current","latest","newer","progress"}
String update_json(const char *current);
