#include "dmlog.h"
#include "dmod.h"
#include <string.h>

#ifndef DMLOG_VERSION_STRING
#   define DMLOG_VERSION_STRING "== dmlog ver. unknown ==\n"
#endif

struct dmlog_ctx
{
    dmlog_ring_t ring;
    char write_buffer[DMOD_LOG_MAX_ENTRY_SIZE];
    dmlog_index_t write_entry_offset;
    char read_buffer[DMOD_LOG_MAX_ENTRY_SIZE];
    dmlog_index_t read_entry_offset;
    char input_read_buffer[DMOD_LOG_MAX_ENTRY_SIZE];
    dmlog_index_t input_read_entry_offset;
    uint32_t lock_recursion;
    uint8_t buffer[4];
};

/* Default DMLoG context */
static dmlog_ctx_t default_ctx = NULL;

/* Whether what is logged is also handed to dmlog_port_putc(): until a reader takes the log from the ring (dmlog_read_next()), which then
 * has it - a console that prints the ring would print it twice */
static bool g_port_mirror_off = false;      /* (zero: it stays out of .data, which the selector of dmod-boot has none of) */

/**
 * @brief The output of the log that belongs to the target (a serial port, the debug unit of the core ...)
 *
 * Every character that is logged is handed over here as well as written to the ring, until something reads the ring. It is what shows
 * the log of the start of a system whose console is not up yet, or whose ring is too small for the start. The default does nothing; a
 * target gives its own (a strong definition replaces this weak one). It is called with the interrupts off: it has to be short and must
 * never wait for the output without a bound.
 *
 * @param c The character.
 */
__attribute__((weak)) void dmlog_port_putc(char c)
{
    (void)c;
}

/* Global stdin flags for Dmod API stored in dmlog format */
static dmlog_input_request_flags_t g_stdin_flags = DMLOG_INPUT_REQUEST_FLAG_LINE_MODE;

/**
 * @brief Lock the DMLoG context for exclusive access.
 * 
 * @param ctx DMLoG context.
 */
static void context_lock(dmlog_ctx_t ctx)
{
    volatile uint32_t timeout = 10000;
    while(ctx->lock_recursion == 0 && (ctx->ring.flags & DMLOG_FLAG_BUSY) && timeout > 0)
    {
        timeout--;
    }
    ctx->ring.flags |= DMLOG_FLAG_BUSY;
    ctx->lock_recursion++;
}

/**
 * @brief Unlock the DMLoG context.
 * 
 * @param ctx DMLoG context.
 */
static void context_unlock(dmlog_ctx_t ctx)
{   
    if(ctx->lock_recursion > 0)
    {
        ctx->lock_recursion--;
    }
    if(ctx->lock_recursion == 0)
    {
        ctx->ring.flags &= ~DMLOG_FLAG_BUSY;
    }
}

/**
 * @brief Wait until the DMLoG context is unlocked.
 * 
 * @param ctx DMLoG context.
 */
static void wait_for_unlock(dmlog_ctx_t ctx)
{
    if(ctx->lock_recursion > 0)
    {
        return; // Already locked by this context
    }
    while(ctx->ring.flags & DMLOG_FLAG_BUSY)
    {
        // Busy wait
    }
}

/**
 * @brief Get the amount of free space in the ring buffer.
 * 
 * @param ctx DMLoG context.
 * @return dmlog_index_t Number of free bytes in the ring buffer.
 */
static dmlog_index_t get_free_space(dmlog_ctx_t ctx)
{
    dmlog_index_t free_space = 0;
    if(ctx->ring.head_offset >= ctx->ring.tail_offset)
    {
        free_space = ctx->ring.buffer_size - (ctx->ring.head_offset - ctx->ring.tail_offset);
    }
    else
    {
        free_space = ctx->ring.tail_offset - ctx->ring.head_offset;
    }
    return free_space > 0 ? free_space - 1 : 0; // Leave one byte empty to distinguish full/empty
}

/**
 * @brief Read a single byte from the tail of the ring buffer.
 * 
 * @param ctx DMLoG context.
 * @param out_byte Pointer to store the read byte.
 * @param out_offset Pointer to store the updated tail offset.
 * @return true if the buffer is empty, false otherwise.
 */
static bool read_byte_from_tail(dmlog_ctx_t ctx, void* out_byte)
{
    bool empty = (ctx->ring.tail_offset == ctx->ring.head_offset);
    if(!empty)
    {
        if(out_byte != NULL)
        {
            *((uint8_t*)out_byte) = ctx->buffer[ctx->ring.tail_offset];
        }
        ctx->ring.tail_offset = (ctx->ring.tail_offset + 1) % ctx->ring.buffer_size;
    }
    return empty;
}

/**
 * @brief Write a single byte to the head of the ring buffer.
 * 
 * @param ctx DMLoG context.
 * @param byte Byte to write.
 * @return true on success, false if the buffer is full.
 */
static bool write_byte_to_tail(dmlog_ctx_t ctx, uint8_t byte)
{
    dmlog_index_t next_head = (ctx->ring.head_offset + 1) % ctx->ring.buffer_size;
    if(next_head == ctx->ring.tail_offset)
    {
        // Buffer full
        return false;
    }
    ctx->buffer[ctx->ring.head_offset] = byte;
    ctx->ring.head_offset = next_head;
    return true;
}

/**
 * @brief Calculate the required size for a DMLoG context with the given buffer size.
 * 
 * @param buffer_size Size of the log buffer in bytes.
 * @return size_t Required size for the DMLoG context.
 */
size_t dmlog_get_required_size(dmlog_index_t buffer_size)
{
    return sizeof(struct dmlog_ctx) + buffer_size - sizeof(((dmlog_ctx_t)0)->buffer);
}

/**
 * @brief Set the provided DMLoG context as the default context.
 * 
 * @param ctx DMLoG context to set as default.
 */
void dmlog_set_as_default(dmlog_ctx_t ctx)
{
    Dmod_EnterCritical();
    default_ctx = ctx;
    Dmod_ExitCritical();
}

/**
 * @brief Get the current default DMLoG context.
 * 
 * @return dmlog_ctx_t Current default DMLoG context.
 */
dmlog_ctx_t dmlog_get_default(void)
{
    Dmod_EnterCritical();
    dmlog_ctx_t ctx = default_ctx;
    Dmod_ExitCritical();
    return ctx;
}

/**
 * @brief Create and initialize a DMLoG context with the provided buffer.
 * 
 * @param buffer Pointer to the memory buffer to use for the log ring.
 * @param buffer_size Size of the provided buffer in bytes.
 * @return dmlog_ctx_t Initialized DMLoG context, or NULL on failure.
 */
dmlog_ctx_t dmlog_create(void *buffer, dmlog_index_t buffer_size)
{
    if (buffer_size < sizeof(dmlog_ring_t))
    {
        DMOD_ASSERT_MSG(false, "Buffer size too small for dmlog_ring_t");
        return NULL;
    }
    Dmod_EnterCritical();
    dmlog_ctx_t ctx = buffer;
    if(dmlog_is_valid(ctx))
    {
        DMOD_ASSERT_MSG(false, "DMLoG context already initialized");
        return NULL;
    }
    memset(buffer, 0, buffer_size);
    dmlog_index_t control_size  = (dmlog_index_t)((uintptr_t)ctx->buffer - (uintptr_t)ctx);
    DMOD_ASSERT_MSG(buffer_size > control_size, "Buffer size too small for control structure");
    
    // Split buffer: use configurable input buffer size
    dmlog_index_t total_buffer_size = buffer_size - control_size;
#ifndef DMLOG_INPUT_BUFFER_SIZE
#define DMLOG_INPUT_BUFFER_SIZE 512
#endif
    dmlog_index_t input_buffer_size = DMLOG_INPUT_BUFFER_SIZE;
    if (input_buffer_size >= total_buffer_size) {
        // Ensure we have at least some space for output
        input_buffer_size = total_buffer_size / 5;  // Fallback to 20% if configured size is too large
    }
    dmlog_index_t output_buffer_size = total_buffer_size - input_buffer_size;
    
    ctx->ring.magic             = DMLOG_MAGIC_NUMBER;
    ctx->ring.buffer_size       = output_buffer_size;
    ctx->ring.buffer            = (uint64_t)((uintptr_t)ctx->buffer);
    ctx->ring.head_offset       = 0;
    ctx->ring.tail_offset       = 0;
    ctx->ring.input_buffer_size = input_buffer_size;
    ctx->ring.input_buffer      = (uint64_t)((uintptr_t)ctx->buffer + output_buffer_size);
    ctx->ring.input_head_offset = 0;
    ctx->ring.input_tail_offset = 0;
    ctx->ring.flags             = 0;
    ctx->write_entry_offset     = 0;
    ctx->read_entry_offset      = 0;
    ctx->input_read_entry_offset = 0;
    ctx->lock_recursion         = 0;
    Dmod_ExitCritical();

    // Log dmlog version string (prepared at compile time)
    dmlog_puts(ctx, DMLOG_VERSION_STRING);

    return ctx;
}

/**
 * @brief Destroy the DMLoG context, invalidating the ring buffer.
 * 
 * @param ctx DMLoG context to destroy.
 */
void dmlog_destroy(dmlog_ctx_t ctx)
{
    Dmod_EnterCritical();
    if(dmlog_is_valid(ctx))
    {
        context_lock(ctx);
        dmlog_clear(ctx);
        ctx->ring.magic = 0;
        context_unlock(ctx);
    }
    Dmod_ExitCritical();
}

/**
 * @brief Check if the DMLoG context is valid.
 * 
 * @param ctx DMLoG context to check.
 * @return true if valid, false otherwise.
 */
bool dmlog_is_valid(dmlog_ctx_t ctx)
{
    Dmod_EnterCritical();
    bool result = ctx != NULL && ctx->ring.magic == DMLOG_MAGIC_NUMBER;
    Dmod_ExitCritical();
    return result;
}

/**
 * @brief Get the amount of space left in the current log entry.
 * 
 * @param ctx DMLoG context.
 * @return dmlog_index_t Number of bytes left in the current entry.
 */
dmlog_index_t dmlog_left_entry_space(dmlog_ctx_t ctx)
{
    dmlog_index_t left_space = 0;
    Dmod_EnterCritical();
    if(dmlog_is_valid(ctx))
    {
        left_space = DMOD_LOG_MAX_ENTRY_SIZE - ctx->write_entry_offset;
    }
    Dmod_ExitCritical();
    return left_space;
}

/**
 * @brief Add a single character to the log.
 * 
 * @param ctx DMLoG context.
 * @param c Character to add.
 * @return true on success, false on failure.
 */
bool dmlog_putc(dmlog_ctx_t ctx, char c)
{
    bool result = false;
    Dmod_EnterCritical();
    if(dmlog_is_valid(ctx))
    {
        context_lock(ctx);
        if(!g_port_mirror_off)
        {
            dmlog_port_putc(c);
        }
        if(ctx->ring.flags & DMLOG_FLAG_CLEAR_BUFFER)
        {
            dmlog_clear(ctx);
            ctx->ring.flags &= ~DMLOG_FLAG_CLEAR_BUFFER;
        }
        if(dmlog_left_entry_space(ctx) == 0)
        {
            dmlog_flush(ctx);
        }
        if(dmlog_left_entry_space(ctx) > 0)
        {
            ctx->write_buffer[ctx->write_entry_offset++] = c;
            result = true;
        }
        if(c == '\n')
        {
            result = dmlog_flush(ctx);
        }
        context_unlock(ctx);
    }
    Dmod_ExitCritical();
    return result;
}

/**
 * @brief Add a string to the log.
 * 
 * @param ctx DMLoG context.
 * @param s String to add.
 * @return true on success, false on failure.
 */
bool dmlog_puts(dmlog_ctx_t ctx, const char *s)
{
    bool result = false;
    Dmod_EnterCritical();
    if(dmlog_is_valid(ctx))
    {
        context_lock(ctx);
        size_t len = strlen(s);
        result = true; // Initialize as success (empty string is valid)
        for(size_t i = 0; i < len; i++)
        {
            if(!dmlog_putc(ctx, s[i]))
            {
                result = false; // Failed
                break;
            }
        }
        if(result && len > 0 && s[len - 1] != '\n')
        {
            result = dmlog_flush(ctx);
        }
        context_unlock(ctx);
    }
    Dmod_ExitCritical();
    return result;
}

/**
 * @brief Add a string with specified length to the log.
 * 
 * @param ctx DMLoG context.
 * @param s String to add.
 * @param n Maximum number of characters to add.
 * @return true on success, false on failure.
 */
bool dmlog_putsn(dmlog_ctx_t ctx, const char *s, size_t n)
{
    bool result = false;
    Dmod_EnterCritical();
    if(dmlog_is_valid(ctx))
    {
        for(size_t i = 0; i < n; i++)
        {
            if(s[i] == '\0')
            {
                break;
            }
            if(!dmlog_putc(ctx, s[i]))
            {
                break;
            }
        }
        result = dmlog_flush(ctx);
    }
    Dmod_ExitCritical();
    return result;
}

/**
 * @brief Get the amount of free space in the log buffer.
 * 
 * @param ctx DMLoG context.
 * @return dmlog_index_t Number of free bytes in the log buffer.
 */
dmlog_index_t dmlog_get_free_space(dmlog_ctx_t ctx)
{
    dmlog_index_t free_space = 0;
    Dmod_EnterCritical();
    if(dmlog_is_valid(ctx))
    {
        free_space = get_free_space(ctx);
    }
    Dmod_ExitCritical();
    return free_space;  
}

/**
 * @brief Flush the current log entry to the ring buffer.
 * 
 * @param ctx DMLoG context.
 * @return true on success, false on failure.
 */
bool dmlog_flush(dmlog_ctx_t ctx)
{
    bool result = false;
    Dmod_EnterCritical();
    if(dmlog_is_valid(ctx))
    {
        context_lock(ctx);
        result = true; // Initialize as success
        for(dmlog_index_t i = 0; i < ctx->write_entry_offset; i++)
        {
            if(get_free_space(ctx) == 0)
            {
                read_byte_from_tail(ctx, NULL); // Discard oldest byte
            }
            if(!write_byte_to_tail(ctx, (uint8_t)ctx->write_buffer[i]))
            {
                result = false; // Buffer full
                break;
            }
        }
        memset(ctx->write_buffer, 0, DMOD_LOG_MAX_ENTRY_SIZE);
        ctx->write_entry_offset = 0;

        context_unlock(ctx);
    }
    Dmod_ExitCritical();
    return result;
}

/**
 * @brief Read the next log entry from the ring buffer.
 * 
 * @param ctx DMLoG context.
 * @return true on success, false on failure.
 */
bool dmlog_read_next(dmlog_ctx_t ctx)
{
    bool result = false;
    Dmod_EnterCritical();
    if(dmlog_is_valid(ctx))
    {
        wait_for_unlock(ctx);
        context_lock(ctx);
        g_port_mirror_off = true;      // a reader has the log now: it is not given twice
        
        // Clear read buffer
        memset(ctx->read_buffer, 0, DMOD_LOG_MAX_ENTRY_SIZE);
        
        dmlog_index_t i = 0;
        for(i = 0; i < DMOD_LOG_MAX_ENTRY_SIZE - 1; i++)
        {
            uint8_t byte;
            if(read_byte_from_tail(ctx, &byte))
            {
                // Buffer empty
                break;
            }
            ctx->read_buffer[i] = (char)byte;
            result = true; // Successfully read at least one byte
            
            // Stop reading at newline (end of entry)
            if(byte == '\n')
            {
                i++; // Include the newline in the entry
                break;
            }
        }
        
        // Null-terminate the read buffer
        if(i < DMOD_LOG_MAX_ENTRY_SIZE)
        {
            ctx->read_buffer[i] = '\0';
        }
        
        ctx->read_entry_offset = 0;
        context_unlock(ctx);
    }
    Dmod_ExitCritical();
    return result;
}

/**
 * @brief Get a reference to the current log entry buffer.
 * 
 * @param ctx DMLoG context.
 * @return const char* Pointer to the current log entry buffer.
 */
const char *dmlog_get_ref_buffer(dmlog_ctx_t ctx)
{
    const char* result = NULL;
    Dmod_EnterCritical();
    if(dmlog_is_valid(ctx))
    {
        result = ctx->read_buffer;
    }
    Dmod_ExitCritical();
    return result;
}

/**
 * @brief Get a single character from the current log entry.
 * 
 * @param ctx DMLoG context.
 * @return char The next character, or '\0' if none available.
 */
char dmlog_getc(dmlog_ctx_t ctx)
{
    char c = '\0';
    Dmod_EnterCritical();
    if(dmlog_is_valid(ctx))
    {
        context_lock(ctx);  
        if(ctx->read_entry_offset >= DMOD_LOG_MAX_ENTRY_SIZE || ctx->read_buffer[ctx->read_entry_offset] == '\0')
        {
            // Need to read next entry
            if(!dmlog_read_next(ctx))
            {
                Dmod_ExitCritical();
                return '\0'; // No more entries
            }
            ctx->read_entry_offset = 0;
        }
        c = ctx->read_buffer[ctx->read_entry_offset++];
        context_unlock(ctx);
    }
    Dmod_ExitCritical();
    return c;
}

/**
 * @brief Get a string from the current log entry.
 * 
 * @param ctx DMLoG context.
 * @param s Buffer to store the string.
 * @param max_len Maximum length of the buffer.
 * @return true on success, false on failure.
 */
bool dmlog_gets(dmlog_ctx_t ctx, char *s, size_t max_len)
{
    bool result = false;
    Dmod_EnterCritical();
    if(dmlog_is_valid(ctx))
    {
        context_lock(ctx);
        size_t i = 0;
        size_t read_len = strlen(ctx->read_buffer);
        
        // Copy from read_buffer starting from current offset
        while(i < max_len - 1 && ctx->read_entry_offset < read_len)
        {
            char c = ctx->read_buffer[ctx->read_entry_offset++];
            s[i++] = c;
            if(c == '\n')
            {
                break; // End of line
            }
        }
        s[i] = '\0'; // Null-terminate
        result = (i > 0);
        context_unlock(ctx);
    }
    Dmod_ExitCritical();
    return result;
}

/**
 * @brief Clear the entire log buffer.
 * 
 * @param ctx DMLoG context.
 */
void dmlog_clear(dmlog_ctx_t ctx)
{
    Dmod_EnterCritical();
    if(dmlog_is_valid(ctx))
    {
        context_lock(ctx);
        ctx->ring.head_offset = 0;
        ctx->ring.tail_offset = 0;
        ctx->ring.buffer = (uint64_t)((uintptr_t)ctx->buffer);
        ctx->ring.input_head_offset = 0;
        ctx->ring.input_tail_offset = 0;
        ctx->write_entry_offset = 0;
        ctx->read_entry_offset = 0;
        ctx->input_read_entry_offset = 0;
        memset(ctx->write_buffer, 0, DMOD_LOG_MAX_ENTRY_SIZE);
        memset(ctx->read_buffer, 0, DMOD_LOG_MAX_ENTRY_SIZE);
        memset(ctx->input_read_buffer, 0, DMOD_LOG_MAX_ENTRY_SIZE);
        memset(ctx->buffer, 0, ctx->ring.buffer_size + ctx->ring.input_buffer_size);
        ctx->ring.flags &= ~(DMLOG_FLAG_CLEAR_BUFFER | DMLOG_FLAG_INPUT_AVAILABLE | DMLOG_FLAG_INPUT_REQUESTED);
        context_unlock(ctx);
    }
    Dmod_ExitCritical();
}

/**
 * @brief Signal the monitor to exit.
 * 
 * @param ctx DMLoG context.
 */
void dmlog_exit_monitor(dmlog_ctx_t ctx)
{
    Dmod_EnterCritical();
    if(dmlog_is_valid(ctx))
    {
        context_lock(ctx);
        ctx->ring.flags |= DMLOG_FLAG_EXIT_REQUESTED;
        context_unlock(ctx);
    }
    Dmod_ExitCritical();
}

/**
 * @brief Get the amount of free space in the input ring buffer.
 * 
 * @param ctx DMLoG context.
 * @return dmlog_index_t Number of free bytes in the input ring buffer.
 */
static dmlog_index_t get_input_free_space(dmlog_ctx_t ctx)
{
    dmlog_index_t free_space = 0;
    if(ctx->ring.input_head_offset >= ctx->ring.input_tail_offset)
    {
        free_space = ctx->ring.input_buffer_size - (ctx->ring.input_head_offset - ctx->ring.input_tail_offset);
    }
    else
    {
        free_space = ctx->ring.input_tail_offset - ctx->ring.input_head_offset;
    }
    return free_space > 0 ? free_space - 1 : 0; // Leave one byte empty to distinguish full/empty
}

/**
 * @brief Read a single byte from the input buffer tail.
 * 
 * @param ctx DMLoG context.
 * @param out_byte Pointer to store the read byte.
 * @return true if the buffer is empty, false otherwise.
 */
static bool read_byte_from_input_tail(dmlog_ctx_t ctx, void* out_byte)
{
    bool empty = (ctx->ring.input_tail_offset == ctx->ring.input_head_offset);
    if(!empty)
    {
        if(out_byte != NULL)
        {
            uint8_t* input_buffer = (uint8_t*)((uintptr_t)ctx->ring.input_buffer);
            *((uint8_t*)out_byte) = input_buffer[ctx->ring.input_tail_offset];
        }
        ctx->ring.input_tail_offset = (ctx->ring.input_tail_offset + 1) % ctx->ring.input_buffer_size;
    }
    return empty;
}

/**
 * @brief Write a single byte to the input buffer head.
 * 
 * @param ctx DMLoG context.
 * @param byte Byte to write.
 * @return true on success, false if the buffer is full.
 */
static bool write_byte_to_input_head(dmlog_ctx_t ctx, uint8_t byte)
{
    dmlog_index_t next_head = (ctx->ring.input_head_offset + 1) % ctx->ring.input_buffer_size;
    if(next_head == ctx->ring.input_tail_offset)
    {
        // Buffer full
        return false;
    }
    uint8_t* input_buffer = (uint8_t*)((uintptr_t)ctx->ring.input_buffer);
    input_buffer[ctx->ring.input_head_offset] = byte;
    ctx->ring.input_head_offset = next_head;
    return true;
}

/**
 * @brief Check if input data is available in the buffer.
 * 
 * @param ctx DMLoG context.
 * @return true if input data is available, false otherwise.
 */
bool dmlog_input_available(dmlog_ctx_t ctx)
{
    bool result = false;
    Dmod_EnterCritical();
    if(dmlog_is_valid(ctx))
    {
        // Check both the ring buffer AND the internal read buffer
        result = (ctx->ring.input_tail_offset != ctx->ring.input_head_offset) ||
                 (ctx->input_read_entry_offset < DMOD_LOG_MAX_ENTRY_SIZE && 
                  ctx->input_read_buffer[ctx->input_read_entry_offset] != '\0');
    }
    Dmod_ExitCritical();
    return result;
}

/**
 * @brief Get the amount of free space in the input buffer.
 * 
 * @param ctx DMLoG context.
 * @return dmlog_index_t Number of free bytes in the input buffer.
 */
dmlog_index_t dmlog_input_get_free_space(dmlog_ctx_t ctx)
{
    dmlog_index_t free_space = 0;
    Dmod_EnterCritical();
    if(dmlog_is_valid(ctx))
    {
        free_space = get_input_free_space(ctx);
    }
    Dmod_ExitCritical();
    return free_space;
}

/**
 * @brief Read a single character from the input buffer.
 * 
 * @param ctx DMLoG context.
 * @return char The next character from input, or '\0' if none available.
 */
char dmlog_input_getc(dmlog_ctx_t ctx)
{
    char c = '\0';
    Dmod_EnterCritical();
    if(dmlog_is_valid(ctx))
    {
        context_lock(ctx);
        
        // Check if we need to read the next entry
        if(ctx->input_read_entry_offset >= DMOD_LOG_MAX_ENTRY_SIZE || 
           ctx->input_read_buffer[ctx->input_read_entry_offset] == '\0')
        {
            // Clear input read buffer
            memset(ctx->input_read_buffer, 0, DMOD_LOG_MAX_ENTRY_SIZE);
            
            // Read next entry from input buffer
            dmlog_index_t i = 0;
            for(i = 0; i < DMOD_LOG_MAX_ENTRY_SIZE - 1; i++)
            {
                uint8_t byte;
                if(read_byte_from_input_tail(ctx, &byte))
                {
                    // Buffer empty
                    break;
                }
                ctx->input_read_buffer[i] = (char)byte;
                
                // Stop reading at newline (end of entry)
                if(byte == '\n')
                {
                    i++; // Include the newline in the entry
                    break;
                }
            }
            
            // Null-terminate the read buffer
            if(i < DMOD_LOG_MAX_ENTRY_SIZE)
            {
                ctx->input_read_buffer[i] = '\0';
            }
            
            ctx->input_read_entry_offset = 0;
            
            // Update flag if buffer is now empty
            if(ctx->ring.input_tail_offset == ctx->ring.input_head_offset)
            {
                ctx->ring.flags &= ~DMLOG_FLAG_INPUT_AVAILABLE;
            }
        }
        
        if(ctx->input_read_buffer[ctx->input_read_entry_offset] != '\0')
        {
            c = ctx->input_read_buffer[ctx->input_read_entry_offset++];
        }
        
        context_unlock(ctx);
    }
    Dmod_ExitCritical();
    return c;
}

/**
 * @brief Read a line from the input buffer.
 * 
 * @param ctx DMLoG context.
 * @param s Buffer to store the string.
 * @param max_len Maximum length of the buffer.
 * @return true on success, false on failure.
 */
bool dmlog_input_gets(dmlog_ctx_t ctx, char *s, size_t max_len)
{
    bool result = false;
    Dmod_EnterCritical();
    if(dmlog_is_valid(ctx))
    {
        context_lock(ctx);
        size_t i = 0;
        
        while(i < max_len - 1)
        {
            char c = dmlog_input_getc(ctx);
            if(c == '\0')
            {
                break; // No more data
            }
            s[i++] = c;
            if(c == '\n')
            {
                break; // End of line
            }
        }
        
        s[i] = '\0'; // Null-terminate
        result = (i > 0);
        context_unlock(ctx);
    }
    Dmod_ExitCritical();
    return result;
}

/**
 * @brief Request input from the user (sets INPUT_REQUESTED flag).
 * 
 * This function sets a flag that the monitor can detect to prompt the user for input.
 * 
 * @param ctx DMLoG context.
 * @param flags Input request flags (e.g., echo off, line mode).
 */
void dmlog_input_request(dmlog_ctx_t ctx, dmlog_input_request_flags_t flags)
{
    Dmod_EnterCritical();
    if(dmlog_is_valid(ctx))
    {
        context_lock(ctx);
        ctx->ring.flags &= ~DMLOG_INPUT_REQUEST_MASK;
        ctx->ring.flags |= DMLOG_FLAG_INPUT_REQUESTED | (flags & DMLOG_INPUT_REQUEST_MASK);
        context_unlock(ctx);
    }
    Dmod_ExitCritical();
}

/**
 * @brief Send a file from the target to the host.
 * 
 * @param ctx DMLoG context.
 * @param src_file_path Path to the source file on the target.
 * @param dst_file_path Path to the destination file on the host.
 * @return true on success, false on failure.
 */
bool dmlog_file_send(dmlog_ctx_t ctx, const char* src_file_path, const char* dst_file_path)
{
    if(!dmlog_is_valid(ctx) || src_file_path == NULL || dst_file_path == NULL)
    {
        DMOD_LOG_ERROR("Invalid parameters for dmlog_file_send\n");
        return false;
    }

    // Note: Cannot be on the stack due to x86 (virtual memory access via gdb)
    dmlog_file_transfer_t* transfer = Dmod_Malloc(sizeof(dmlog_file_transfer_t));
    if(transfer == NULL)
    {
        DMOD_LOG_ERROR("Cannot allocate file transfer structure\n");
        return false;
    }
    memset(transfer, 0, sizeof(*transfer));
    strncpy(transfer->host_file_name, dst_file_path, sizeof(transfer->host_file_name) - 1);
    transfer->chunk_size = DMLOG_FILE_TRANSFER_CHUNK_SIZE;
    void* buffer = Dmod_Malloc(transfer->chunk_size);
    if(buffer == NULL)
    {
        DMOD_LOG_ERROR("Cannot allocate file transfer buffer\n");
        Dmod_Free(transfer);
        return false;
    }

    transfer->buffer_address = (uint64_t)(uintptr_t)buffer;
    transfer->offset = 0;

    DMOD_LOG_INFO("transfer struct addr: %p\n", (void*)transfer);
    
    void* file = Dmod_FileOpen(src_file_path, "rb");
    if(file == NULL)
    {
        DMOD_LOG_ERROR("Cannot open file: %s\n", src_file_path);
        Dmod_Free(buffer);
        Dmod_Free(transfer);
        return false;
    }

    transfer->total_size = Dmod_FileSize(file);
    
    bool result = true;
    for(transfer->offset = 0; result && transfer->offset < transfer->total_size; )
    {
        uint32_t left_bytes = transfer->total_size - transfer->offset;
        transfer->chunk_size = (left_bytes < DMLOG_FILE_TRANSFER_CHUNK_SIZE) ? left_bytes : DMLOG_FILE_TRANSFER_CHUNK_SIZE;
        uint32_t read_bytes = Dmod_FileRead(buffer, 1, transfer->chunk_size, file);
        if(read_bytes != transfer->chunk_size)
        {
            DMOD_LOG_ERROR("Cannot read file: %s\n", src_file_path);
            result = false;
            break;
        }
        context_lock(ctx);
        ctx->ring.file_transfer = (uint64_t)(uintptr_t)transfer;
        ctx->ring.flags |= DMLOG_FLAG_FILE_SEND_REQ;
        context_unlock(ctx);

        // TODO: Add timeout mechanism - currently it is not possible
        // due to gdb synchronization issues.
        while(((ctx->ring.flags & DMLOG_FLAG_FILE_SEND_REQ) != 0));

        if(transfer->status != 0)
        {
            DMOD_LOG_ERROR("Cannot send file - host reported error %s\n", strerror(transfer->status));
            result = false;
            break;
        }
        
        transfer->offset += transfer->chunk_size;
    }

    context_lock(ctx);
    ctx->ring.file_transfer = 0;
    ctx->ring.flags &= ~DMLOG_FLAG_FILE_SEND_REQ;
    context_unlock(ctx);

    Dmod_Free(buffer);
    Dmod_FileClose(file);
    Dmod_Free(transfer);

    return result;
}

/**
 * @brief Receive a file from the host to the target.
 * 
 * @param ctx DMLoG context.
 * @param src_file_path Path to the source file on the host.
 * @param dst_file_path Path to the destination file on the target.
 * @return true on success, false on failure.
 */
bool dmlog_file_receive(dmlog_ctx_t ctx, const char* src_file_path, const char* dst_file_path)
{
    if(!dmlog_is_valid(ctx) || src_file_path == NULL || dst_file_path == NULL)
    {
        return false;
    }
    dmlog_file_transfer_t *transfer = Dmod_Malloc(sizeof(dmlog_file_transfer_t));
    if(transfer == NULL)
    {
        DMOD_LOG_ERROR("Cannot allocate file transfer structure\n");
        return false;
    }

    if(strlen(dst_file_path) >= sizeof(transfer->host_file_name))
    {
        DMOD_LOG_ERROR("Destination file path too long: %s\n", dst_file_path);
        Dmod_Free(transfer);
        return false;
    }

    memset(transfer, 0, sizeof(transfer));
    strncpy(transfer->host_file_name, src_file_path, sizeof(transfer->host_file_name) - 1);
    transfer->chunk_size = DMLOG_FILE_TRANSFER_CHUNK_SIZE;
    void* buffer = Dmod_Malloc(transfer->chunk_size);
    if(buffer == NULL)
    {
        DMOD_LOG_ERROR("Cannot allocate file transfer buffer\n");
        Dmod_Free(transfer);
        return false;
    }

    transfer->buffer_address = (uint64_t)(uintptr_t)buffer;
    transfer->offset = 0;
    
    void* file = Dmod_FileOpen(src_file_path, "wb");
    if(file == NULL)
    {
        Dmod_Free(buffer);
        Dmod_Free(transfer);
        DMOD_LOG_ERROR("Cannot open file for writing: %s\n", dst_file_path);
        return false;
    }

    transfer->total_size = 0; // Will be set by the host
    
    bool result = true;
    for(transfer->offset = 0; result && (transfer->offset < transfer->total_size || transfer->total_size == 0); )
    {
        transfer->chunk_size = DMLOG_FILE_TRANSFER_CHUNK_SIZE;

        context_lock(ctx);
        ctx->ring.file_transfer = (uint64_t)(uintptr_t)transfer;
        ctx->ring.flags |= DMLOG_FLAG_FILE_RECV_REQ;
        context_unlock(ctx);

        // TODO: Add timeout mechanism - currently it is not possible due to gdb synchronization issues.
        while(((ctx->ring.flags & DMLOG_FLAG_FILE_RECV_REQ) != 0));

        if(transfer->status != 0)
        {
            DMOD_LOG_ERROR("Cannot receive file - host reported error %s\n", strerror(transfer->status));
            result = false;
            break;
        }

        if(transfer->chunk_size == 0 || transfer->total_size == 0)
        {
            DMOD_LOG_WARN("Empty file received: %s\n", dst_file_path);
            break;
        }
        size_t written_bytes = Dmod_FileWrite(buffer, 1, transfer->chunk_size, file);
        if(written_bytes != transfer->chunk_size)
        {
            DMOD_LOG_ERROR("Cannot receive file - cannot write data to %s\n", dst_file_path);
            result = false;
            break;
        }
        transfer->offset += transfer->chunk_size;
    }

    context_lock(ctx);
    ctx->ring.file_transfer = 0;
    ctx->ring.flags &= ~DMLOG_FLAG_FILE_RECV_REQ;
    context_unlock(ctx);

    Dmod_Free(buffer);
    Dmod_FileClose(file);
    Dmod_Free(transfer);

    return result;
}

#ifndef DMLOG_DONT_IMPLEMENT_DMOD_API
/**
 * @brief Built-in raw kernel write function for DMLoG.
 *
 * Writes a buffer directly to the dmlog output ring, bypassing stdio and
 * the Dmod_FileWrite/DMOD_STDOUT abstraction. This backs Dmod_Printf and
 * every other DMOD output function that falls back to raw kernel I/O.
 *
 * @param Buffer Data to write.
 * @param Size Number of bytes to write.
 * @return size_t Number of bytes actually written.
 */
DMOD_INPUT_API_DECLARATION( Dmod, 1.0, size_t ,_WriteKernel, ( const void* Buffer, size_t Size ) )
{
    dmlog_ctx_t ctx = dmlog_get_default();
    if(ctx == NULL || Buffer == NULL)
    {
        return 0;
    }

    const char* bytes = (const char*)Buffer;
    size_t written = 0;
    while(written < Size)
    {
        if(!dmlog_putc(ctx, bytes[written]))
        {
            break;
        }
        written++;
    }
    dmlog_flush(ctx);

    return written;
}

/**
 * @brief How long Dmod_ReadKernel() sleeps between checks for host input
 *
 * A latency/wake-up trade-off, not a protocol constant: the host has no way to
 * signal the target, so input is only ever noticed by looking.
 */
#define DMLOG_INPUT_POLL_MS 10u

/**
 * @brief Built-in raw kernel read function for DMLoG.
 *
 * Reads up to Size bytes directly from the dmlog input buffer, bypassing
 * stdio and the Dmod_FileRead/DMOD_STDIN abstraction. If no input is
 * available, requests input from the host (using the global stdin flags
 * for ECHO/LINE mode) and waits. This backs Dmod_Getc, Dmod_Gets and every
 * other DMOD input function that falls back to raw kernel I/O.
 *
 * @param Buffer Buffer to read into.
 * @param Size Maximum number of bytes to read.
 * @return size_t Number of bytes actually read.
 */
DMOD_INPUT_API_DECLARATION( Dmod, 1.0, size_t ,_ReadKernel, ( void* Buffer, size_t Size ) )
{
    dmlog_ctx_t ctx = dmlog_get_default();
    if(ctx == NULL || Buffer == NULL || Size == 0)
    {
        return 0;
    }

    char* bytes = (char*)Buffer;

    while(!dmlog_input_available(ctx))
    {
        dmlog_input_request(ctx, g_stdin_flags);
        Dmod_ThreadSleep(DMLOG_INPUT_POLL_MS);
    }

    size_t read_count = 0;
    while(read_count < Size && dmlog_input_available(ctx))
    {
        bytes[read_count++] = dmlog_input_getc(ctx);
    }

    return read_count;
}

/*
 * g_stdin_flags (below) only controls Dmod_ReadKernel()'s raw-console input
 * requests - it has no effect on a process whose stdin is actually bound to
 * a real file (e.g. a tty attached via `tty attach` / redirection), since
 * that path never goes through Dmod_ReadKernel at all. For a bound stdin,
 * Dmod_Getc/Dmod_Gets go through Dmod_FileRead -> the driver mounted at that
 * path, so ECHO/CANONICAL there is controlled by that driver's own ioctl,
 * not this dmlog-local state. The command/flag numbers below intentionally
 * duplicate dmtty_ioctl_cmd_get_flags/set_flags and the dmtty_flag_echo/
 * canonical/isig bits (see dmtty_types.h) rather than taking a build
 * dependency on dmtty from this foundational module - only dmtty currently
 * implements this ioctl.
 * dmtty's private commands start at DMDRVI_IOCTL_CUSTOM_BASE (0x1000) since
 * dmtty 1.1 - keep these in sync with dmtty_types.h.
 */
#define DMTTY_IOCTL_CMD_GET_FLAGS 0x1000
#define DMTTY_IOCTL_CMD_SET_FLAGS 0x1001
#define DMTTY_FLAG_ECHO      ((uint32_t)(1u << 0))
#define DMTTY_FLAG_CANONICAL ((uint32_t)(1u << 1))
#define DMTTY_FLAG_ISIG      ((uint32_t)(1u << 2))

/**
 * @brief Get the current kernel-level input flags (dmlog's own strong override of
 *        Dmod_GetKernelInputFlags - see dmod_sal.h).
 *
 * These are the flags Dmod_ReadKernel() honors via dmlog_input_request(): the raw-console
 * request protocol used whenever a stream has no file bound to it, completely independent
 * of any bound driver's own flags/ioctl.
 *
 * @return uint32_t Current flags (DMOD_STDIN_FLAG_ECHO, DMOD_STDIN_FLAG_CANONICAL).
 */
DMOD_INPUT_API_DECLARATION( Dmod, 1.0, uint32_t, _GetKernelInputFlags, ( void ) )
{
    uint32_t flags = 0;

    // Convert dmlog flags to DMOD_STDIN_FLAG format
    // ECHO_OFF in dmlog means no ECHO flag in DMOD
    if(!(g_stdin_flags & DMLOG_INPUT_REQUEST_FLAG_ECHO_OFF))
    {
        flags |= DMOD_STDIN_FLAG_ECHO;
    }
    // LINE_MODE in dmlog means CANONICAL in DMOD
    if(g_stdin_flags & DMLOG_INPUT_REQUEST_FLAG_LINE_MODE)
    {
        flags |= DMOD_STDIN_FLAG_CANONICAL;
    }

    return flags;
}

/**
 * @brief Set the kernel-level input flags (dmlog's own strong override of
 *        Dmod_SetKernelInputFlags - see dmod_sal.h).
 *
 * Updates g_stdin_flags, which governs Dmod_ReadKernel()'s subsequent raw-console input
 * requests via dmlog_input_request().
 *
 * @param Flags New flags (DMOD_STDIN_FLAG_ECHO, DMOD_STDIN_FLAG_CANONICAL).
 * @return int 0 on success.
 */
DMOD_INPUT_API_DECLARATION( Dmod, 1.0, int, _SetKernelInputFlags, ( uint32_t Flags ) )
{
    // Convert DMOD_STDIN_FLAG format to dmlog flags
    g_stdin_flags = DMLOG_INPUT_REQUEST_FLAG_DEFAULT;

    // No ECHO flag in DMOD means ECHO_OFF in dmlog
    if(!(Flags & DMOD_STDIN_FLAG_ECHO))
    {
        g_stdin_flags |= DMLOG_INPUT_REQUEST_FLAG_ECHO_OFF;
    }
    // CANONICAL in DMOD means LINE_MODE in dmlog
    if(Flags & DMOD_STDIN_FLAG_CANONICAL)
    {
        g_stdin_flags |= DMLOG_INPUT_REQUEST_FLAG_LINE_MODE;
    }

    return 0;
}

/**
 * @brief Get the current stdin flags.
 *
 * Returns the current stdin flags: ECHO, CANONICAL and ISIG (signal mode).
 * Resolves DMOD_STDIN exactly like Dmod_FileRead/Dmod_FileWrite do (see
 * Dmod_LockStdio): if nothing is bound, falls back to Dmod_GetKernelInputFlags(),
 * the flags used by Dmod_ReadKernel; otherwise queries the bound driver via ioctl.
 *
 * @return uint32_t Current stdin flags (DMOD_STDIN_FLAG_ECHO, DMOD_STDIN_FLAG_CANONICAL,
 * DMOD_STDIN_FLAG_ISIG).
 */
DMOD_INPUT_API_DECLARATION( Dmod, 1.0, uint32_t, _Stdin_GetFlags, ( void ) )
{
    void* resolvedFile = Dmod_LockStdio(DMOD_STDIN);
    if (resolvedFile == NULL)
    {
        return Dmod_GetKernelInputFlags();
    }

    uint32_t tty_flags = 0;
    int result = Dmod_Ioctl(resolvedFile, DMTTY_IOCTL_CMD_GET_FLAGS, &tty_flags);
    Dmod_UnlockStdio(DMOD_STDIN);

    if (result != 0)
    {
        return Dmod_GetKernelInputFlags();
    }

    uint32_t flags = 0;
    if (tty_flags & DMTTY_FLAG_ECHO)      flags |= DMOD_STDIN_FLAG_ECHO;
    if (tty_flags & DMTTY_FLAG_CANONICAL) flags |= DMOD_STDIN_FLAG_CANONICAL;
    if (tty_flags & DMTTY_FLAG_ISIG)      flags |= DMOD_STDIN_FLAG_ISIG;
    return flags;
}

/**
 * @brief Set the stdin flags.
 *
 * Sets the stdin flags that control ECHO, CANONICAL and ISIG (signal
 * mode) for subsequent Dmod_Getc and Dmod_Gets calls.
 * Resolves DMOD_STDIN exactly like Dmod_FileRead/Dmod_FileWrite do (see
 * Dmod_LockStdio): if nothing is bound, falls back to Dmod_SetKernelInputFlags(),
 * the flags used by Dmod_ReadKernel; otherwise sets them directly on the bound
 * driver via ioctl.
 *
 * The vocabulary names ECHO, CANONICAL and ISIG (signal mode: dmtty's line
 * discipline turns the interrupt character into SIGINT for the foreground
 * process). The three bits follow @p Flags exactly: a shell line editor
 * round-trips GetFlags() and keeps signal mode while it turns echo and
 * canonical off for its own editing, and a binary-protocol receiver on the
 * console (dmell's ymodem command) passes 0 - signal mode off - so the
 * interrupt character inside its stream is data again instead of SIGINT.
 * The ioctl changes only the bits this vocabulary speaks and leaves every
 * other bit of the driver's current flags alone, read back first. A bound
 * file that does not answer the read-back (not a terminal) is set blindly,
 * exactly as before.
 *
 * A driver bound to DMOD_STDIN that itself falls back to Dmod_ReadKernel/
 * Dmod_WriteKernel when unbound underneath (e.g. dmtty's default, unbound
 * /dev/tty - see dmtty's handle_read()/handle_write()) is responsible for
 * forwarding to Dmod_SetKernelInputFlags() itself in that case, exactly as
 * it forwards reads/writes there - from here, such a driver is indistinguishable
 * from one that is genuinely bound to a real backing file.
 *
 * @param Flags New stdin flags (DMOD_STDIN_FLAG_ECHO, DMOD_STDIN_FLAG_CANONICAL,
 * DMOD_STDIN_FLAG_ISIG).
 * @return int 0 on success.
 */
DMOD_INPUT_API_DECLARATION( Dmod, 1.0, int, _Stdin_SetFlags, ( uint32_t Flags ) )
{
    void* resolvedFile = Dmod_LockStdio(DMOD_STDIN);
    if (resolvedFile == NULL)
    {
        return Dmod_SetKernelInputFlags(Flags);
    }

    /* Read the driver's current flags back so the bits this vocabulary does
     * not describe (anything added later) survive the call; a driver
     * that does not answer the query keeps the old blind-set behaviour. */
    uint32_t tty_flags = 0;
    if (Dmod_Ioctl(resolvedFile, DMTTY_IOCTL_CMD_GET_FLAGS, &tty_flags) != 0)
    {
        tty_flags = 0;
    }
    tty_flags &= ~(DMTTY_FLAG_ECHO | DMTTY_FLAG_CANONICAL | DMTTY_FLAG_ISIG);
    if (Flags & DMOD_STDIN_FLAG_ECHO)      tty_flags |= DMTTY_FLAG_ECHO;
    if (Flags & DMOD_STDIN_FLAG_CANONICAL) tty_flags |= DMTTY_FLAG_CANONICAL;
    if (Flags & DMOD_STDIN_FLAG_ISIG)      tty_flags |= DMTTY_FLAG_ISIG;
    int result = Dmod_Ioctl(resolvedFile, DMTTY_IOCTL_CMD_SET_FLAGS, &tty_flags);
    Dmod_UnlockStdio(DMOD_STDIN);
    return result;
}

#endif // DMLOG_DONT_IMPLEMENT_DMOD_API