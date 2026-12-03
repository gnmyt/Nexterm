module.exports = {
    async up(queryInterface) {
        const tables = await queryInterface.showAllTables();
        if (!tables.includes("entries")) return;

        await queryInterface.sequelize.query("UPDATE entries SET renderer = 'display' WHERE renderer = 'guac'");
    },
};
