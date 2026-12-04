module.exports = {
    async up(queryInterface, Sequelize) {
        await queryInterface.addColumn("credentials", "entryId", {
            type: Sequelize.INTEGER,
            allowNull: true,
            references: { model: "entries", key: "id" },
            onDelete: "CASCADE",
        });
    },
};
