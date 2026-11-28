/* util.c -- C support for the utilities module.

   Copyright (C) 2026 Torstein Tauno Svendsen

   This program is free software; you can redistribute it and/or modify
   it under the terms of the GNU General Public License as published by
   the Free Software Foundation; either version 2 of the License, or
   (at your option) any later version.  */

/* Command line argument ind, given the address cim's Argv returns.  */
char *sw_argument (long argv, long ind)
{
  return ((char **) argv)[ind];
}
