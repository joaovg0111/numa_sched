/* Prints the topology scx_numa will use. Needs no BPF toolchain. */
#include <stdio.h>
#include "topo.h"

int main(void)
{
	static struct topo t;

	if (topo_load(&t))
		return 1;
	topo_print(&t, stdout);
	return 0;
}
