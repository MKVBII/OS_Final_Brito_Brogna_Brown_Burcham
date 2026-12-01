/*
 * init_inventory.c a small tool to create or inspect the database
 *
 * USAGE
 *   ./init_inventory                 -> 200 items, 500 of each (the default)
 *   ./init_inventory 300 50          -> 300 items, 50 of each
 *   ./init_inventory --dump          -> print the current inventory as CSV
 *
 * WHY WE NEED IT
 *   Every test run changes the stock levels. To compare scheduling or cache
 *   policies FAIRLY, each run must start from the exact same inventory.
 *   The run scripts call this before every single run.
 **/
#include "common.h"

#include <stdlib.h>
#include <string.h>

#define INVENTORY_PATH "data/inventory.dat"

int main(int argc, char **argv)
{
    init_dirs();

    // "--dump": print what's in the file
    if (argc > 1 && strcmp(argv[1], "--dump") == 0) {
        if (inventory_open(INVENTORY_PATH) != 0) {
            fprintf(stderr, "no inventory file yet — run ./init_inventory first\n");
            return 1;
        }
        printf("item_id,name,quantity,bin_id\n");
        InventoryRecord page[RECORDS_PER_PAGE];
        for (int p = 0; p < inventory_num_pages(); p++) {
            inventory_read_page(p, page);
            for (int i = 0; i < RECORDS_PER_PAGE; i++)
                if (page[i].item_id >= 0)
                    printf("%d,%s,%d,%d\n", page[i].item_id, page[i].name,
                           page[i].quantity, page[i].bin_id);
        }
        inventory_close();
        return 0;
    }

    // otherwise: build a fresh file
    int n   = (argc > 1) ? atoi(argv[1]) : 200;
    int qty = (argc > 2) ? atoi(argv[2]) : 500;
    if (n < 1) n = 1;

    if (inventory_create(INVENTORY_PATH, n, qty) != 0) return 1;
    printf("Created %s: %d items x %d units (%d pages of %d records)\n",
           INVENTORY_PATH, n, qty,
           (n + RECORDS_PER_PAGE - 1) / RECORDS_PER_PAGE, RECORDS_PER_PAGE);
    return 0;
}
