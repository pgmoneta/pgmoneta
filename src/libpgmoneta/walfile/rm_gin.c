/*
 * Copyright (C) 2027 The pgmoneta community
 *
 * Redistribution and use in source and binary forms, with or without modification,
 * are permitted provided that the following conditions are met:
 *
 * 1. Redistributions of source code must retain the above copyright notice, this list
 * of conditions and the following disclaimer.
 *
 * 2. Redistributions in binary form must reproduce the above copyright notice, this
 * list of conditions and the following disclaimer in the documentation and/or other
 * materials provided with the distribution.
 *
 * 3. Neither the name of the copyright holder nor the names of its contributors may
 * be used to endorse or promote products derived from this software without specific
 * prior written permission.
 *
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS" AND ANY
 * EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE IMPLIED WARRANTIES
 * OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL
 * THE COPYRIGHT HOLDER OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL,
 * SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT
 * OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION)
 * HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR
 * TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF THIS
 * SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 */

#include <utils.h>
#include <walfile/rm.h>
#include <walfile/rm_gin.h>
#include <walfile/wal_reader.h>

#include <stddef.h>
#include <string.h>

/*
 * Describe the actions of a recompressed data leaf. nactions, the segment
 * sizes and nitems all come from the WAL, so every step is checked against
 * the length of the block data.
 */
static char*
desc_recompress_leaf(char* buf, char* data, size_t len)
{
   struct gin_xlog_recompress_data_leaf* insertData = (struct gin_xlog_recompress_data_leaf*)data;
   char* walbuf = NULL;
   char* end = NULL;
   int i;

   if (data == NULL || len < sizeof(struct gin_xlog_recompress_data_leaf))
   {
      return buf;
   }

   walbuf = data + sizeof(struct gin_xlog_recompress_data_leaf);
   end = data + len;

   buf = pgmoneta_format_and_append(buf, " %d segments:", (int)insertData->nactions);

   for (i = 0; i < insertData->nactions; i++)
   {
      uint8_t a_segno = 0;
      uint8_t a_action = 0;
      uint16_t nitems = 0;

      if (end - walbuf < 2)
      {
         goto truncated;
      }
      a_segno = (uint8_t)walbuf[0];
      a_action = (uint8_t)walbuf[1];
      walbuf += 2;

      if (a_action == GIN_SEGMENT_INSERT ||
          a_action == GIN_SEGMENT_REPLACE)
      {
         struct gin_posting_list plist;
         size_t newsegsize = 0;

         if ((size_t)(end - walbuf) < offsetof(struct gin_posting_list, bytes))
         {
            goto truncated;
         }
         memcpy(&plist, walbuf, offsetof(struct gin_posting_list, bytes));
         newsegsize = SIZE_OF_GIN_POSTING_LIST(&plist);
         if ((size_t)(end - walbuf) < newsegsize)
         {
            goto truncated;
         }
         if ((size_t)(end - walbuf) < SHORTALIGN(newsegsize))
         {
            walbuf = end;
         }
         else
         {
            walbuf += SHORTALIGN(newsegsize);
         }
      }

      if (a_action == GIN_SEGMENT_ADDITEMS)
      {
         if ((size_t)(end - walbuf) < sizeof(uint16_t))
         {
            goto truncated;
         }
         memcpy(&nitems, walbuf, sizeof(uint16_t));
         walbuf += sizeof(uint16_t);
         if ((size_t)(end - walbuf) < (size_t)nitems * sizeof(struct item_pointer_data))
         {
            goto truncated;
         }
         walbuf += (size_t)nitems * sizeof(struct item_pointer_data);
      }

      switch (a_action)
      {
         case GIN_SEGMENT_ADDITEMS:
            buf = pgmoneta_format_and_append(buf, " %d (add %d items)", a_segno, nitems);
            break;
         case GIN_SEGMENT_DELETE:
            buf = pgmoneta_format_and_append(buf, " %d (delete)", a_segno);
            break;
         case GIN_SEGMENT_INSERT:
            buf = pgmoneta_format_and_append(buf, " %d (insert)", a_segno);
            break;
         case GIN_SEGMENT_REPLACE:
            buf = pgmoneta_format_and_append(buf, " %d (replace)", a_segno);
            break;
         default:
            buf = pgmoneta_format_and_append(buf, " %d unknown action %d ???", a_segno, a_action);
            /* cannot decode unrecognized actions further */
            break;
      }
   }
   return buf;

truncated:
   return pgmoneta_format_and_append(buf, " (truncated)");
}

char*
pgmoneta_wal_gin_desc(char* buf, struct decoded_xlog_record* record)
{
   char* rec = record->main_data;
   uint8_t info = record->header.xl_info & ~XLR_INFO_MASK;

   switch (info)
   {
      case XLOG_GIN_CREATE_PTREE:
         /* no further information */
         break;
      case XLOG_GIN_INSERT:
      {
         struct gin_xlog_insert* xlrec = (struct gin_xlog_insert*)rec;

         if (rec == NULL || record->main_data_len < sizeof(struct gin_xlog_insert))
         {
            break;
         }

         buf = pgmoneta_format_and_append(buf, "isdata: %c isleaf: %c",
                                          (xlrec->flags & GIN_INSERT_ISDATA) ? 'T' : 'F',
                                          (xlrec->flags & GIN_INSERT_ISLEAF) ? 'T' : 'F');
         if (!(xlrec->flags & GIN_INSERT_ISLEAF) &&
             record->main_data_len >= sizeof(struct gin_xlog_insert) + sizeof(struct block_id_data) + sizeof(block_number))
         {
            char* payload = rec + sizeof(struct gin_xlog_insert);
            block_number leftChildBlkno;
            block_number rightChildBlkno;

            leftChildBlkno = BLOCK_ID_GET_BLOCK_NUMBER((block_id)payload);
            payload += sizeof(struct block_id_data);
            rightChildBlkno = BLOCK_ID_GET_BLOCK_NUMBER((block_id)payload);
            payload += sizeof(block_number);
            buf = pgmoneta_format_and_append(buf, " children: %u/%u",
                                             leftChildBlkno, rightChildBlkno);
         }
         if (XLogRecHasBlockImage(record, 0))
         {
            if (XLOG_REC_BLOCK_IMAGE_APPLY(record, 0))
            {
               buf = pgmoneta_format_and_append(buf, " (full page image)");
            }
            else
            {
               buf = pgmoneta_format_and_append(buf, " (full page image, for WAL verification)");
            }
         }
         else
         {
            size_t payload_len = 0;
            char* payload = pgmoneta_wal_get_record_block_data(record, 0, &payload_len);

            if (payload == NULL)
            {
               /* No block data to describe */
            }
            else if (!(xlrec->flags & GIN_INSERT_ISDATA))
            {
               /* isDelete comes straight from the WAL, so read it as a byte instead of a bool */
               if (payload_len > offsetof(struct gin_xlog_insert_entry, isDelete))
               {
                  uint8_t is_delete = (uint8_t)payload[offsetof(struct gin_xlog_insert_entry, isDelete)];

                  buf = pgmoneta_format_and_append(buf, " isdelete: %c", is_delete ? 'T' : 'F');
               }
            }
            else if (xlrec->flags & GIN_INSERT_ISLEAF)
            {
               buf = desc_recompress_leaf(buf, payload, payload_len);
            }
            else
            {
               struct gin_xlog_insert_data_internal* insertData =
                  (struct gin_xlog_insert_data_internal*)payload;

               if (payload_len >= sizeof(struct gin_xlog_insert_data_internal))
               {
                  buf = pgmoneta_format_and_append(buf, " pitem: %u-%u/%u",
                                                   POSTING_ITEM_GET_BLOCK_NUMBER(&insertData->newitem),
                                                   ITEM_POINTER_GET_BLOCK_NUMBER(&insertData->newitem.key),
                                                   ITEM_POINTER_GET_OFFSET_NUMBER(&insertData->newitem.key));
               }
            }
         }
      }
      break;
      case XLOG_GIN_SPLIT:
      {
         struct gin_xlog_split* xlrec = (struct gin_xlog_split*)rec;

         buf = pgmoneta_format_and_append(buf, "isrootsplit: %c",
                                          (((struct gin_xlog_split*)rec)->flags & GIN_SPLIT_ROOT) ? 'T' : 'F');
         buf = pgmoneta_format_and_append(buf, " isdata: %c isleaf: %c",
                                          (xlrec->flags & GIN_INSERT_ISDATA) ? 'T' : 'F',
                                          (xlrec->flags & GIN_INSERT_ISLEAF) ? 'T' : 'F');
      }
      break;
      case XLOG_GIN_VACUUM_PAGE:
         /* no further information */
         break;
      case XLOG_GIN_VACUUM_DATA_LEAF_PAGE:
      {
         if (XLogRecHasBlockImage(record, 0))
         {
            if (XLOG_REC_BLOCK_IMAGE_APPLY(record, 0))
            {
               buf = pgmoneta_format_and_append(buf, " (full page image)");
            }
            else
            {
               buf = pgmoneta_format_and_append(buf, " (full page image, for WAL verification)");
            }
         }
         else
         {
            size_t leaf_len = 0;
            struct gin_xlog_vacuum_data_leaf_page* xlrec =
               (struct gin_xlog_vacuum_data_leaf_page*)pgmoneta_wal_get_record_block_data(record, 0, &leaf_len);

            /* No block data, or too short to hold the header: nothing to describe */
            if (xlrec != NULL && leaf_len >= sizeof(struct gin_xlog_vacuum_data_leaf_page))
            {
               buf = desc_recompress_leaf(buf, (char*)&xlrec->data, leaf_len);
            }
         }
      }
      break;
      case XLOG_GIN_DELETE_PAGE:
         /* no further information */
         break;
      case XLOG_GIN_UPDATE_META_PAGE:
         /* no further information */
         break;
      case XLOG_GIN_INSERT_LISTPAGE:
         /* no further information */
         break;
      case XLOG_GIN_DELETE_LISTPAGE:
         buf = pgmoneta_format_and_append(buf, "ndeleted: %d",
                                          ((struct gin_xlog_delete_list_pages*)rec)->ndeleted);
         break;
   }
   return buf;
}
