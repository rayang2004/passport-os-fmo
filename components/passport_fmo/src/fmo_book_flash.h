#pragma once
#include "fmo_book.h"
namespace fmo {
// Read-only migration source. It remains intact after the new selector commits.
BookLoad load_legacy_contact_book(ContactBook *);
BookLoad flash_book_load(ContactBook *);
bool flash_book_save(const ContactBook &);
// An absent key is a successful lookup with found=false.
bool flash_book_find(uint32_t uid,const char *call,Contact *,bool *found,bool *room=nullptr,
                     unsigned *free_slots=nullptr);
bool flash_book_page(unsigned offset,Contact *,unsigned limit,unsigned *total,bool recent,
                     uint32_t *generation=nullptr);
// Full bucket-order traversal with one selector and validation. Callback
// cannot call flash-book APIs; discard staged output on Unavailable.
BookLoad flash_book_visit(void *,bool (*)(void *,const Contact &),unsigned *total);
}
