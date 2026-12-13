// SPDX-License-Identifier: GPL-3.0-or-later

#include <mach-o/dyld_images.h>
#include <mach-o/loader.h>
#include <mach/mach.h>
#include <stdint.h>
#include <stdio.h>

int main(void) {
  struct task_dyld_info info = {};
  mach_msg_type_number_t count = TASK_DYLD_INFO_COUNT;
  kern_return_t kr = task_info(mach_task_self(), TASK_DYLD_INFO, (task_info_t)&info, &count);
  if (kr != KERN_SUCCESS) {
    printf("task_info failed: %d\n", kr);
    return 1;
  }
  if (info.all_image_info_format != TASK_DYLD_ALL_IMAGE_INFO_64) {
    printf("unexpected format: %d\n", info.all_image_info_format);
    return 1;
  }
  if (!info.all_image_info_addr || !info.all_image_info_size) {
    printf("empty dyld info: addr=%llx size=%llu\n",
           (unsigned long long)info.all_image_info_addr,
           (unsigned long long)info.all_image_info_size);
    return 1;
  }
  const struct dyld_all_image_infos* infos =
      (const struct dyld_all_image_infos*)(uintptr_t)info.all_image_info_addr;
  printf("dyld_info addr=%#llx size=%llu version=%u mh=%p\n",
         (unsigned long long)info.all_image_info_addr,
         (unsigned long long)info.all_image_info_size,
         infos->version, (const void*)infos->dyldImageLoadAddress);
  fflush(stdout);
  if (!infos->dyldImageLoadAddress) {
    printf("null dyldImageLoadAddress\n");
    return 1;
  }
  const struct mach_header_64* mh = (const struct mach_header_64*)infos->dyldImageLoadAddress;
  if (mh->magic != MH_MAGIC_64 || (mh->filetype != MH_DYLINKER && mh->filetype != MH_DYLIB)) {
    printf("unexpected dyld header: magic=%#x filetype=%u\n", mh->magic, mh->filetype);
    return 1;
  }
  puts("done");
  return 0;
}
